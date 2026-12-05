// Host test for src/kmcmd.c -- the MAKCU V4 command set (text KM_API and the
// MAK_API binary opcodes).
//
// kmcmd.c is portable by construction (no MMIO, no TinyUSB, no
// injection_wire.h), and the Makefile recipe passes only -Isrc, so a wire
// header creeping in breaks this build rather than the product.
//
// The reply BYTES are the contract here: MAKCU host software is the caller and
// parses them, so every expectation is an exact byte string taken from the
// official V4 documentation (makcu.com/api and /api/versions, V4.122 official):
//   query      "<result>\r\n>>> "
//   mutation   silent with echo off; "<line>\r\n>>> " with echo on
//   error      "ERR\r\n>>> "
//   version    "km.MAKCU\r\n>>> ", never echoed
//   binary     DE AD LEN:u16 CMD PAYLOAD; SET accepted -> nothing;
//              rejected -> DE AD 01 00 CMD FF

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "kmcmd.h"

// --- the sink -------------------------------------------------------------------

#define SINK_MAX 512

typedef struct {
    int16_t dx, dy, wheel, pan;
} step_t;

static step_t g_steps[SINK_MAX];
static uint32_t g_step_count;

static uint32_t g_mask_writes[SINK_MAX];
static uint32_t g_mask_hold[SINK_MAX];
static uint32_t g_mask_time[SINK_MAX];
static uint32_t g_mask_count;

static uint32_t g_physical_masks[SINK_MAX];
static uint32_t g_physical_count;

static uint8_t g_abs_masks[SINK_MAX];
static int16_t g_abs_values[SINK_MAX][KMCMD_PAD_CHANNELS];
static uint32_t g_abs_count;
static uint32_t g_abs_hold_ms;
static bool g_abs_hold_active;

static bool g_ready;
static kmcmd_device_class_t g_device_class;
static uint32_t g_refuse_after;  // further sink calls accepted before "busy"

static uint32_t g_now;
static bool g_obs_valid;
static kmcmd_observation_t g_obs;
// When set, emitted motion shows up in the observation, as the PC would see it.
static bool g_obs_follows;

static bool sink_take(void)
{
    if (g_refuse_after == 0u) {
        return false;
    }
    g_refuse_after--;
    return true;
}

static bool sink_relative(void *ctx, int16_t dx, int16_t dy, int16_t wheel, int16_t pan)
{
    (void)ctx;
    if (!sink_take()) {
        return false;
    }
    if (g_step_count < SINK_MAX) {
        g_steps[g_step_count++] = (step_t){dx, dy, wheel, pan};
    }
    if (g_obs_follows) {
        g_obs.sum_x += dx;
        g_obs.sum_y += dy;
    }
    return true;
}

static bool sink_buttons(void *ctx, uint32_t mask, uint32_t hold_ms)
{
    (void)ctx;
    if (!sink_take()) {
        return false;
    }
    if (g_mask_count < SINK_MAX) {
        g_mask_hold[g_mask_count] = hold_ms;
        g_mask_time[g_mask_count] = g_now;
        g_mask_writes[g_mask_count++] = mask;
    }
    return true;
}

static bool sink_physical_mask(void *ctx, uint32_t mask)
{
    (void)ctx;
    if (!sink_take()) {
        return false;
    }
    if (g_physical_count < SINK_MAX) {
        g_physical_masks[g_physical_count++] = mask;
    }
    return true;
}

static bool sink_absolute(void *ctx, uint8_t mask, const int16_t normalized[KMCMD_PAD_CHANNELS],
                          bool expect_hold)
{
    (void)ctx;
    if (expect_hold && !g_abs_hold_active) {
        return false;
    }
    if (!sink_take()) {
        return false;
    }
    if (g_abs_count < SINK_MAX) {
        g_abs_masks[g_abs_count] = mask;
        memcpy(g_abs_values[g_abs_count], normalized, sizeof(g_abs_values[0]));
        g_abs_count++;
    }
    g_abs_hold_active = false;
    return true;
}

static bool sink_absolute_hold(void *ctx, uint32_t ms)
{
    (void)ctx;
    if (!sink_take()) {
        return false;
    }
    g_abs_hold_ms = ms;
    g_abs_hold_active = true;
    return true;
}

static bool sink_absolute_hold_active(void *ctx)
{
    (void)ctx;
    return g_abs_hold_active;
}

static bool sink_ready(void *ctx)
{
    (void)ctx;
    return g_ready;
}

static kmcmd_device_class_t sink_device_class(void *ctx)
{
    (void)ctx;
    return g_device_class;
}

static bool sink_observe(void *ctx, kmcmd_observation_t *out)
{
    (void)ctx;
    if (!g_obs_valid) {
        return false;
    }
    *out = g_obs;
    return true;
}

static uint32_t sink_millis(void *ctx)
{
    (void)ctx;
    return g_now;
}

static const kmcmd_ops_t k_ops = {
    .relative = sink_relative,
    .buttons = sink_buttons,
    .physical_mask = sink_physical_mask,
    .absolute = sink_absolute,
    .absolute_hold = sink_absolute_hold,
    .absolute_hold_active = sink_absolute_hold_active,
    .ready = sink_ready,
    .device_class = sink_device_class,
    .observe = sink_observe,
    .millis = sink_millis,
    .ctx = NULL,
};

static void setup(void)
{
    g_step_count = 0u;
    g_mask_count = 0u;
    g_physical_count = 0u;
    g_abs_count = 0u;
    g_abs_hold_ms = 0u;
    g_abs_hold_active = false;
    g_ready = true;
    g_device_class = KMCMD_DEVICE_MOUSE;
    g_refuse_after = 0xFFFFFFFFu;
    g_now = 1000u;
    g_obs_valid = true;
    memset(&g_obs, 0, sizeof(g_obs));
    g_obs_follows = false;
    kmcmd_init(&k_ops);
}

// --- reply helpers ----------------------------------------------------------------

static uint8_t g_out[KMCMD_REPLY_MAX];
static uint32_t g_out_len;

static void line(const char *text)
{
    memset(g_out, 0xCC, sizeof(g_out));
    g_out_len = kmcmd_line(text, g_out, sizeof(g_out));
}

static void frame(uint8_t cmd, const uint8_t *payload, uint32_t len)
{
    memset(g_out, 0xCC, sizeof(g_out));
    g_out_len = kmcmd_frame(cmd, payload, len, g_out, sizeof(g_out));
}

static void expect_bytes(const void *bytes, uint32_t n)
{
    if (g_out_len != n || memcmp(g_out, bytes, n) != 0) {
        fprintf(stderr, "expected %u bytes, got %u:", n, g_out_len);
        for (uint32_t i = 0u; i < g_out_len; ++i) {
            fprintf(stderr, " %02X", g_out[i]);
        }
        fprintf(stderr, "\n");
        assert(false);
    }
}

static void expect(const char *text)
{
    expect_bytes(text, (uint32_t)strlen(text));
}

static void expect_line(const char *cmd, const char *reply)
{
    line(cmd);
    expect(reply);
}

#define EXPECT_FRAME(cmd, payload, len, ...)                \
    do {                                                    \
        static const uint8_t want_[] = {__VA_ARGS__};       \
        frame((cmd), (payload), (len));                     \
        expect_bytes(want_, (uint32_t)sizeof(want_));       \
    } while (0)

// Run the step loop until nothing is pending, one millisecond per step.
static void drain(void)
{
    uint32_t iterations = 0u;
    while (kmcmd_pending() && iterations < 100000u) {
        (void)kmcmd_step();
        g_now++;
        iterations++;
    }
    assert(!kmcmd_pending());
}

static int32_t total_dx(void)
{
    int32_t sum = 0;
    for (uint32_t i = 0u; i < g_step_count; ++i) {
        sum += g_steps[i].dx;
    }
    return sum;
}

static int32_t total_dy(void)
{
    int32_t sum = 0;
    for (uint32_t i = 0u; i < g_step_count; ++i) {
        sum += g_steps[i].dy;
    }
    return sum;
}

// --- before init -------------------------------------------------------------------

// The client port is fed only after init, but zero BSS must already be the
// client-facing default: MAKCU framing, echo off.
static void test_defaults_are_correct_before_init(void)
{
    assert(kmcmd_mode() == KMCMD_MODE_MAKCU);
    assert(!kmcmd_echo());
    assert(kmcmd_baud() == KMCMD_BAUD_DEFAULT);
    expect_line("km.version()", "km.MAKCU\r\n>>> ");
    // Nothing is wired, so a setter is refused -- audibly.
    expect_line("km.move(1,1)", "ERR\r\n>>> ");
    assert(strcmp(kmcmd_last_refusal(), "nosink") == 0);
}

// --- text framing -----------------------------------------------------------------

static void test_version_probe(void)
{
    setup();
    expect_line("km.version()", "km.MAKCU\r\n>>> ");
    // The V4.039+ tolerant parser: blanks, the py-lib's `#id` tag, no prefix.
    expect_line("  km.version()  ", "km.MAKCU\r\n>>> ");
    expect_line("km.version()#7", "km.MAKCU\r\n>>> ");
    expect_line(".version()", "km.MAKCU\r\n>>> ");
    expect_line("version()", "km.MAKCU\r\n>>> ");
    // Never echoed, even with echo on.
    expect_line("km.echo(1)", "km.echo(1)\r\n>>> ");
    expect_line("km.version()", "km.MAKCU\r\n>>> ");
}

static void test_queries_answer_result_then_prompt(void)
{
    setup();
    expect_line("km.left()", "0\r\n>>> ");
    expect_line("km.echo()", "0\r\n>>> ");
    expect_line("km.api_version()", "1\r\n>>> ");
    expect_line("km.moving()", "0\r\n>>> ");
    expect_line("km.autorelease()", "0\r\n>>> ");
    expect_line("km.buttons()", "0\r\n>>> ");
    expect_line("km.baud()", "115200\r\n>>> ");
    expect_line("km.screen()", "km.screen(1920,1080)\r\n>>> ");
    expect_line("km.getpos()", "km.getpos(960,540)\r\n>>> ");
}

static void test_mutations_are_silent_with_echo_off(void)
{
    setup();
    expect_line("km.move(10,-3)", "");
    expect_line("km.left(1)", "");
    expect_line("km.left(0)", "");
    expect_line("km.wheel(-1)", "");
    expect_line("km.heartbeat()", "");
    drain();
    assert(total_dx() == 10 && total_dy() == -3);
}

static void test_echo_on_echoes_the_line(void)
{
    setup();
    // The command that turns echo on is itself answered with echo on.
    expect_line("km.echo(1)", "km.echo(1)\r\n>>> ");
    expect_line("km.move(10,-3)", "km.move(10,-3)\r\n>>> ");
    expect_line("km.left()", "km.left()\r\n0\r\n>>> ");
    expect_line("km.bogus()", "km.bogus()\r\nERR\r\n>>> ");
    // Echo is of the line as received, less outer blanks.
    expect_line("  km.move(1,1)#3 ", "km.move(1,1)#3\r\n>>> ");
    expect_line("km.echo()", "km.echo()\r\n1\r\n>>> ");
    // Turning it off is silent, as every mutation now is.
    expect_line("km.echo(0)", "");
    expect_line("km.move(1,1)", "");
    expect_line("km.echo(2)", "ERR\r\n>>> ");
}

static void test_errors_are_err(void)
{
    setup();
    expect_line("km.bogus()", "ERR\r\n>>> ");
    expect_line("garbage", "ERR\r\n>>> ");
    expect_line("km.move", "ERR\r\n>>> ");
    expect_line("km.move(1)", "ERR\r\n>>> ");
    expect_line("km.move(40000,0)", "ERR\r\n>>> ");
    expect_line("km.move(1,x2)", "ERR\r\n>>> ");
    expect_line("km.left(3)", "ERR\r\n>>> ");
    // Unsupported on this hardware: answered as the spec says a device
    // without the capability does.
    const char *const unsupported[] = {
        "km.down(4)",       "km.up(4)",          "km.init()",
        "km.press(4)",      "km.string(\"hi\")", "km.isdown(4)",
        "km.multidown(4,5)", "km.multiup(4,5)",  "km.multipress(4,5)",
        "km.mask(4,1)",     "km.remap(4,5)",     "km.keys(1)",
        "km.controller_state()", "km.controller(1)", "km.controller_mask(1,1)",
        "km.controller_physical()", "km.controller_clear()", "km.controller_axes()",
        "km.controller_buttons()", "km.device()", "km.serial()",
        "km.info()",        "km.help()",         "km.catch_ml()",
        "km.flick(1,1)",    "km.turbo(1,500)",   "km.stream(keyboard)",
        "km.stream(controller,1)", "km.move_mask(1,0,0,0)", "km.wheel_mask(0,1)",
        "km.lock_mx(1)",    "km.lock_mw-(1)",
    };
    for (uint32_t i = 0u; i < sizeof(unsupported) / sizeof(unsupported[0]); ++i) {
        expect_line(unsupported[i], "ERR\r\n>>> ");
    }
    assert(!kmcmd_pending());
}

static void test_blank_lines_get_no_reply(void)
{
    setup();
    expect_line("", "");
    expect_line("   ", "");
    expect_line(")", "");
    assert(kmcmd_accepted() == 0u && kmcmd_refused() == 0u);
}

static void test_tolerant_parser(void)
{
    setup();
    expect_line("km.left(1))#12", "");  // junk after ')'
    expect_line("km.move(5,6", "");     // missing ')'
    expect_line("km.move(1.9,-2.5)", "");  // decimals truncate
    expect_line("move(3,4)", "");
    expect_line("km.move(1,1,)", "");   // trailing comma
    // Extra path parameters are accepted and the displacement is exact.
    expect_line("km.move(100,50,8,40,25,80,10)", "");
    drain();
    assert(total_dx() == 5 + 1 + 3 + 1 + 100);
    assert(total_dy() == 6 - 2 + 4 + 1 + 50);
    assert(g_mask_count == 1u && g_mask_writes[0] == KMCMD_BUTTON_LEFT);
}

static void test_kmbox_and_off_modes(void)
{
    setup();
    kmcmd_set_mode(KMCMD_MODE_KMBOX);
    expect_line("km.left()", "0\r\n");
    expect_line("km.move(1,1)", "");
    expect_line("km.bogus()", "ERR\r\n");
    expect_line("km.echo(1)", "");  // no echo framing in kmbox mode
    expect_line("km.move(1,1)", "");
    kmcmd_set_mode(KMCMD_MODE_OFF);
    expect_line("km.version()", "");
}

static void test_reply_is_bounded(void)
{
    setup();
    expect_line("km.echo(1)", "km.echo(1)\r\n>>> ");
    uint8_t small[8];
    memset(small, 0xCC, sizeof(small));
    const uint32_t n = kmcmd_line("km.screen()", small, 5u);
    assert(n == 5u);
    assert(memcmp(small, "km.sc", 5u) == 0);
    assert(small[5] == 0xCC);
}

// --- buttons --------------------------------------------------------------------

static void test_button_query_reports_ownership(void)
{
    setup();
    // 0: nothing.
    expect_line("km.left()", "0\r\n>>> ");
    // 1: the forwarded report shows it and software does not hold it.
    g_obs.buttons = 0x01u;
    expect_line("km.left()", "1\r\n>>> ");
    expect_line("km.right()", "0\r\n>>> ");
    // 3: physical down, and software has just asked for it too.
    expect_line("km.left(1)", "");
    expect_line("km.left()", "3\r\n>>> ");
    // Once the press is on the wire the PC sees the OR, and the physical bit
    // is no longer visible under the injected one: 2.
    drain();
    expect_line("km.left()", "2\r\n>>> ");
    // 2 alone: injected, no physical.
    g_obs.buttons = 0x02u;
    expect_line("km.right(1)", "");
    drain();
    expect_line("km.right()", "2\r\n>>> ");
    // ms1/ms2 are side1/side2.
    g_obs.buttons = 0x08u;
    expect_line("km.ms1()", "1\r\n>>> ");
    expect_line("km.side1()", "1\r\n>>> ");
    expect_line("km.ms2(1)", "");
    expect_line("km.side2()", "2\r\n>>> ");
    // A button the host has masked is invisible (the tap is after the mask).
    g_obs.buttons = 0x00u;
    expect_line("km.middle_mask(1)", "");
    drain();
    expect_line("km.middle()", "0\r\n>>> ");
    // Without telemetry, physical reads released.
    g_obs_valid = false;
    expect_line("km.left()", "2\r\n>>> ");
}

static void test_button_changes_wait_for_a_free_slot(void)
{
    setup();
    g_refuse_after = 0u;  // the FPGA's one-deep queue is busy
    expect_line("km.left(1)", "");  // still accepted: state, sent when free
    (void)kmcmd_step();
    assert(g_mask_count == 0u && kmcmd_pending());
    g_refuse_after = 0xFFFFFFFFu;
    drain();
    assert(g_mask_count == 1u && g_mask_writes[0] == KMCMD_BUTTON_LEFT && g_mask_hold[0] == 0u);
    // Silent release (2): forget the press without sending a release.
    expect_line("km.left(2)", "");
    drain();
    assert(g_mask_count == 1u);
}

static void test_click_count_and_hold(void)
{
    setup();
    // count 3, hold 100: presses 200 ms apart (hold then an equal gap), each
    // released by the engine after its hold.
    expect_line("km.click(1,3,100)", "");
    drain();
    assert(g_mask_count == 3u);
    for (uint32_t i = 0u; i < 3u; ++i) {
        assert(g_mask_writes[i] == KMCMD_BUTTON_LEFT);
        assert(g_mask_hold[i] == 100u);
        assert(g_mask_time[i] == 1000u + 200u * i);
    }
    // Default hold is random 35..75 ms.
    setup();
    expect_line("km.click(2)", "");
    drain();
    assert(g_mask_count == 1u && g_mask_writes[0] == KMCMD_BUTTON_RIGHT);
    assert(g_mask_hold[0] >= 35u && g_mask_hold[0] <= 75u);
    // count without hold: random hold each, gap equal to it.
    setup();
    expect_line("km.click(3,2)", "");
    drain();
    assert(g_mask_count == 2u);
    assert(g_mask_time[1] - g_mask_time[0] == 2u * g_mask_hold[0]);
    // Ranges: button 1..5, count 1..255, hold 1..5000.
    setup();
    expect_line("km.click(1,255,5000)", "");
    expect_line("km.click(0)", "ERR\r\n>>> ");
    expect_line("km.click(6)", "ERR\r\n>>> ");
    expect_line("km.click(1,0)", "ERR\r\n>>> ");
    expect_line("km.click(1,256)", "ERR\r\n>>> ");
    expect_line("km.click(1,1,0)", "ERR\r\n>>> ");
    expect_line("km.click(1,1,5001)", "ERR\r\n>>> ");
    expect_line("km.click()", "ERR\r\n>>> ");
}

static void test_click_on_a_held_button_restores_it(void)
{
    setup();
    expect_line("km.left(1)", "");
    drain();
    expect_line("km.click(1,1,50)", "");
    drain();
    // The press carries the held mask; the engine restores it after the hold,
    // so the mirror never owes a release.
    assert(g_mask_count == 2u && g_mask_writes[1] == KMCMD_BUTTON_LEFT && g_mask_hold[1] == 50u);
    expect_line("km.left(0)", "");
    drain();
    assert(g_mask_count == 3u && g_mask_writes[2] == 0u);
}

static void test_masks_and_locks(void)
{
    setup();
    expect_line("km.left_mask(1)", "");
    expect_line("km.lock_ml()", "1\r\n>>> ");
    expect_line("km.left_mask()", "1\r\n>>> ");
    expect_line("km.lock_ms2(1)", "");
    drain();
    assert(g_physical_count >= 1u);
    assert(g_physical_masks[g_physical_count - 1u] == (KMCMD_BUTTON_LEFT | KMCMD_BUTTON_SIDE2));
    expect_line("km.lock_ml(0)", "");
    expect_line("km.side2_mask(0)", "");
    drain();
    assert(g_physical_masks[g_physical_count - 1u] == 0u);
    expect_line("km.left_mask(2)", "ERR\r\n>>> ");
    // No axis mask in the FPGA: reading one says unlocked, clearing one is
    // what it already is, setting one is ERR.
    expect_line("km.lock_mx()", "0\r\n>>> ");
    expect_line("km.lock_my+(0)", "");
    expect_line("km.lock_mx(1)", "ERR\r\n>>> ");
    expect_line("km.move_mask(0,0,0,0)", "");
    expect_line("km.wheel_mask(0,0)", "");
    expect_line("km.move_mask(0,0,0,1)", "ERR\r\n>>> ");
}

// --- streams --------------------------------------------------------------------

static void test_buttons_stream(void)
{
    uint8_t ev[64];
    setup();
    expect_line("km.buttons(1)", "");
    expect_line("km.buttons()", "1\r\n>>> ");
    g_obs.buttons = 0x01u;
    (void)kmcmd_step();
    assert(kmcmd_take_events(ev, sizeof(ev)) == 6u);
    assert(memcmp(ev, "km.\x01\r\n", 6u) == 0);
    (void)kmcmd_step();
    assert(kmcmd_take_events(ev, sizeof(ev)) == 0u);  // only changes
    g_obs.buttons = 0x00u;
    (void)kmcmd_step();
    assert(kmcmd_take_events(ev, sizeof(ev)) == 6u);
    assert(memcmp(ev, "km.\x00\r\n", 6u) == 0);
    // Mode 3: the bare mask byte. The period argument is accepted.
    expect_line("km.buttons(3,10)", "");
    g_obs.buttons = 0x12u;
    (void)kmcmd_step();
    assert(kmcmd_take_events(ev, sizeof(ev)) == 1u && ev[0] == 0x12u);
    expect_line("km.buttons(0)", "");
    g_obs.buttons = 0x00u;
    (void)kmcmd_step();
    assert(kmcmd_take_events(ev, sizeof(ev)) == 0u);
    expect_line("km.buttons(4)", "ERR\r\n>>> ");
}

static void test_binary_input_stream(void)
{
    uint8_t ev[64];
    setup();
    static const uint8_t on[] = {1u, 1u};
    frame(KMCMD_OP_INPUT_STREAM, on, 2u);
    expect_bytes("", 0u);
    static const uint8_t kind[] = {1u};
    EXPECT_FRAME(KMCMD_OP_INPUT_STREAM, kind, 1u, 0xDE, 0xAD, 0x01, 0x00, 0x52, 0x01);
    g_obs.buttons = 0x05u;
    (void)kmcmd_step();
    static const uint8_t want[] = {0xDE, 0xAD, 0x03, 0x00, 0x53, 0x01, 0x00, 0x01,
                                   0xDE, 0xAD, 0x03, 0x00, 0x53, 0x01, 0x02, 0x01};
    assert(kmcmd_take_events(ev, sizeof(ev)) == sizeof(want));
    assert(memcmp(ev, want, sizeof(want)) == 0);
    // Keyboard and controller kinds: no such input here.
    static const uint8_t kbd[] = {2u, 1u};
    EXPECT_FRAME(KMCMD_OP_INPUT_STREAM, kbd, 2u, 0xDE, 0xAD, 0x01, 0x00, 0x52, 0xFF);
    // km.stream(mouse) is the same stream.
    expect_line("km.stream(mouse)", "1\r\n>>> ");
    expect_line("km.stream(mouse,0)", "");
    EXPECT_FRAME(KMCMD_OP_BUTTONS, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x10, 0x00);
}

// --- motion -----------------------------------------------------------------------

static void test_large_move_is_split_and_sums_exactly(void)
{
    setup();
    expect_line("km.move(300,-450)", "");
    expect_line("km.moving()", "1\r\n>>> ");
    drain();
    assert(total_dx() == 300 && total_dy() == -450);
    for (uint32_t i = 0u; i < g_step_count; ++i) {
        assert(g_steps[i].dx <= KMCMD_STEP_MAX && g_steps[i].dx >= -KMCMD_STEP_MAX);
        assert(g_steps[i].dy <= KMCMD_STEP_MAX && g_steps[i].dy >= -KMCMD_STEP_MAX);
    }
    expect_line("km.moving()", "0\r\n>>> ");
    // move_now is the same displacement.
    expect_line("km.move_now(7,8)", "");
    drain();
    assert(total_dx() == 307 && total_dy() == -442);
}

static void test_segments_subdivide(void)
{
    setup();
    expect_line("km.move(64,0,8)", "");
    drain();
    assert(g_step_count == 8u && total_dx() == 64);
}

static void test_wheel_is_one_notch_per_step(void)
{
    setup();
    expect_line("km.wheel(3)", "");
    expect_line("km.pan(-2)", "");  // kept: this device has the axis
    drain();
    int32_t wheel = 0;
    int32_t pan = 0;
    for (uint32_t i = 0u; i < g_step_count; ++i) {
        assert(g_steps[i].wheel >= -1 && g_steps[i].wheel <= 1);
        wheel += g_steps[i].wheel;
        pan += g_steps[i].pan;
    }
    assert(wheel == 3 && pan == -2);
}

static void test_a_refusing_sink_keeps_the_budget(void)
{
    setup();
    expect_line("km.move(100,0)", "");
    g_refuse_after = 0u;
    assert(!kmcmd_step());
    assert(kmcmd_pending_counts() == 100u);
    g_refuse_after = 0xFFFFFFFFu;
    drain();
    assert(total_dx() == 100);
    assert(kmcmd_dropped() == 1u);
}

static void test_refusals_by_device_and_link(void)
{
    setup();
    g_ready = false;
    expect_line("km.move(1,1)", "ERR\r\n>>> ");
    assert(strcmp(kmcmd_last_refusal(), "notready") == 0);
    // Queries need no link.
    expect_line("km.left()", "0\r\n>>> ");
    g_ready = true;
    g_device_class = KMCMD_DEVICE_PAD;
    expect_line("km.left(1)", "ERR\r\n>>> ");
    assert(strcmp(kmcmd_last_refusal(), "nomouse") == 0);
    g_device_class = KMCMD_DEVICE_NONE;
    expect_line("km.click(1)", "ERR\r\n>>> ");
    g_device_class = KMCMD_DEVICE_MOUSE;
    expect_line("km.move(500,0)", "");
    expect_line("km.left(1)", "");
    kmcmd_set_link(false);
    assert(!kmcmd_pending());
    drain();
    assert(g_step_count == 0u && g_mask_count == 0u);
}

// --- pointer estimate -------------------------------------------------------------

static void test_getpos_screen_moveto(void)
{
    setup();
    g_obs_follows = true;
    expect_line("km.getpos()", "km.getpos(960,540)\r\n>>> ");
    // Every forwarded report moves the estimate, physical motion included.
    g_obs.sum_x += 10;
    g_obs.sum_y -= 5;
    expect_line("km.getpos()", "km.getpos(970,535)\r\n>>> ");
    // screen(w,h) sets the size and centres the estimate.
    expect_line("km.screen(800,600)", "");
    expect_line("km.screen()", "km.screen(800,600)\r\n>>> ");
    expect_line("km.getpos()", "km.getpos(400,300)\r\n>>> ");
    expect_line("km.screen(0,600)", "ERR\r\n>>> ");
    expect_line("km.screen(32768,600)", "ERR\r\n>>> ");
    // Clamped to the screen.
    g_obs.sum_x += 5000;
    expect_line("km.getpos()", "km.getpos(799,300)\r\n>>> ");
    expect_line("km.moveto(500,350)", "");
    drain();
    expect_line("km.getpos()", "km.getpos(500,350)\r\n>>> ");
    expect_line("km.moveto(-1,0)", "ERR\r\n>>> ");
    expect_line("km.moveto(32767,0)", "ERR\r\n>>> ");
    // A target past the screen edge is the edge.
    expect_line("km.moveto(32766,0)", "");
    drain();
    expect_line("km.getpos()", "km.getpos(799,0)\r\n>>> ");
}

static void test_silent_moves_clicks_and_returns(void)
{
    setup();
    g_obs_follows = true;
    expect_line("km.screen(800,600)", "");
    expect_line("km.silent(500,300)", "");
    expect_line("km.moving()", "1\r\n>>> ");
    drain();
    assert(g_mask_count == 1u && g_mask_writes[0] == KMCMD_BUTTON_LEFT);
    assert(g_mask_hold[0] >= 35u && g_mask_hold[0] <= 75u);
    // Out by 100, click, back by 100; the click comes after the last step out.
    assert(total_dx() == 0);
    expect_line("km.getpos()", "km.getpos(400,300)\r\n>>> ");
}

static void test_getpos_without_telemetry_counts_own_motion(void)
{
    setup();
    g_obs_valid = false;
    expect_line("km.move(-60,40)", "");
    drain();
    expect_line("km.getpos()", "km.getpos(900,580)\r\n>>> ");
}

// --- settings ---------------------------------------------------------------------

static void test_baud(void)
{
    setup();
    expect_line("km.baud()", "115200\r\n>>> ");
    expect_line("km.baud(4000000)", "");
    expect_line("km.baud()", "4000000\r\n>>> ");
    expect_line("km.baud(0)", "");  // 0 means 115200
    expect_line("km.baud()", "115200\r\n>>> ");
    expect_line("km.baud(9600)", "ERR\r\n>>> ");
    assert(kmcmd_baud() == KMCMD_BAUD_DEFAULT);
}

static void test_autorelease_and_heartbeat(void)
{
    setup();
    expect_line("km.autorelease(100)", "");
    expect_line("km.autorelease()", "100\r\n>>> ");
    expect_line("km.left(1)", "");
    (void)kmcmd_step();
    assert(g_mask_count == 1u);
    g_now += 90u;
    expect_line("km.heartbeat()", "");  // restarts the timer
    g_now += 90u;
    (void)kmcmd_step();
    assert(g_mask_count == 1u);
    g_now += 10u;
    (void)kmcmd_step();
    assert(g_mask_count == 2u && g_mask_writes[1] == 0u);
    expect_line("km.left()", "0\r\n>>> ");
    expect_line("km.autorelease(60001)", "ERR\r\n>>> ");
    expect_line("km.autorelease(0)", "");
    expect_line("km.heartbeat(1)", "ERR\r\n>>> ");
}

// --- MAK_API binary -----------------------------------------------------------------

static void test_binary_identity_and_versions(void)
{
    setup();
    EXPECT_FRAME(KMCMD_OP_DEVICE, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x02, 0x01);
    EXPECT_FRAME(KMCMD_OP_FIRMWARE_VERSION, NULL, 0u, 0xDE, 0xAD, 0x04, 0x00, 0x04, 0x01, 0x00,
                 0x00, 0x00);
    EXPECT_FRAME(KMCMD_OP_API_VERSION, NULL, 0u, 0xDE, 0xAD, 0x04, 0x00, 0x70, 0x01, 0x00, 0x00,
                 0x00);
    g_device_class = KMCMD_DEVICE_PAD;
    EXPECT_FRAME(KMCMD_OP_DEVICE, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x02, 0x00);
}

static void test_binary_baud_frames(void)
{
    setup();
    // The legacy frames count CMD in LEN; the payload is still four bytes.
    assert(kmcmd_frame_payload_length(KMCMD_OP_SET_BAUD, 5u) == 4u);
    assert(kmcmd_frame_payload_length(KMCMD_OP_SET_BAUD, 4u) == 4u);
    assert(kmcmd_frame_payload_length(KMCMD_OP_SET_BAUD, 2u) == 4u);
    assert(kmcmd_frame_payload_length(KMCMD_OP_SET_BAUD, 8u) == 7u);
    assert(kmcmd_frame_payload_length(KMCMD_OP_GET_BAUD, 0u) == 0u);
    assert(kmcmd_frame_payload_length(KMCMD_OP_GET_BAUD, 1u) == 0u);
    assert(kmcmd_frame_payload_length(KMCMD_OP_MOVE, 4u) == 4u);

    EXPECT_FRAME(KMCMD_OP_GET_BAUD, NULL, 0u, 0xDE, 0xAD, 0x04, 0x00, 0xA4, 0x00, 0xC2, 0x01,
                 0x00);
    // The py-lib's 4 Mbaud switch: DE AD 05 00 A5 00 09 3D 00. Accepted, so
    // silent; the rate reads back.
    static const uint8_t fast[] = {0x00, 0x09, 0x3D, 0x00};
    frame(KMCMD_OP_SET_BAUD, fast, 4u);
    expect_bytes("", 0u);
    assert(kmcmd_baud() == KMCMD_BAUD_FAST);
    EXPECT_FRAME(KMCMD_OP_GET_BAUD, NULL, 0u, 0xDE, 0xAD, 0x04, 0x00, 0xA4, 0x00, 0x09, 0x3D,
                 0x00);
    static const uint8_t bad[] = {0x80, 0x25, 0x00, 0x00};  // 9600
    EXPECT_FRAME(KMCMD_OP_SET_BAUD, bad, 4u, 0xDE, 0xAD, 0x01, 0x00, 0xA5, 0xFF);
    expect_line("km.baud()", "4000000\r\n>>> ");
}

static void test_binary_mouse_commands(void)
{
    setup();
    static const uint8_t move[] = {0x2C, 0x01, 0xF6, 0xFF};  // 300, -10
    frame(KMCMD_OP_MOVE, move, 4u);
    expect_bytes("", 0u);
    static const uint8_t wheel[] = {0xFE, 0xFF};  // -2
    frame(KMCMD_OP_WHEEL, wheel, 2u);
    expect_bytes("", 0u);
    EXPECT_FRAME(KMCMD_OP_MOVING, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x66, 0x01);
    drain();
    assert(total_dx() == 300 && total_dy() == -10);
    EXPECT_FRAME(KMCMD_OP_MOVING, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x66, 0x00);

    // Buttons: SET silent; GET is the injected shadow, 0/1 only.
    EXPECT_FRAME(KMCMD_OP_LEFT, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x11, 0x00);
    static const uint8_t press[] = {1u};
    frame(KMCMD_OP_LEFT + 1u, press, 1u);  // right
    expect_bytes("", 0u);
    g_obs.buttons = 0x01u;  // physical left: not in the shadow
    EXPECT_FRAME(KMCMD_OP_LEFT, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x11, 0x00);
    EXPECT_FRAME(KMCMD_OP_LEFT + 1u, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x12, 0x01);
    EXPECT_FRAME(KMCMD_OP_PHYS_BUTTONS, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x55, 0x01);
    static const uint8_t three[] = {3u};
    EXPECT_FRAME(KMCMD_OP_LEFT, three, 1u, 0xDE, 0xAD, 0x01, 0x00, 0x11, 0xFF);

    // Masks and LOCK.
    frame(KMCMD_OP_LEFT_MASK, press, 1u);
    expect_bytes("", 0u);
    static const uint8_t t0[] = {0u};
    EXPECT_FRAME(KMCMD_OP_LOCK, t0, 1u, 0xDE, 0xAD, 0x01, 0x00, 0x60, 0x01);
    static const uint8_t lock_x[] = {5u, 1u};
    EXPECT_FRAME(KMCMD_OP_LOCK, lock_x, 2u, 0xDE, 0xAD, 0x01, 0x00, 0x60, 0xFF);
    static const uint8_t unlock_x[] = {5u, 0u};
    frame(KMCMD_OP_LOCK, unlock_x, 2u);
    expect_bytes("", 0u);
    static const uint8_t masks[] = {0u, 0u, 0u, 0u};
    EXPECT_FRAME(KMCMD_OP_MOVE_MASK, masks, 4u, 0xDE, 0xAD, 0x01, 0x00, 0x16, 0xFF);

    // INJECT_SNAPSHOT: buttons, locks, then zeros to 40 bytes.
    frame(KMCMD_OP_INJECT_SNAPSHOT, NULL, 0u);
    assert(g_out_len == 5u + KMCMD_SNAPSHOT_SIZE);
    static const uint8_t head[] = {0xDE, 0xAD, 40u, 0x00, 0x56, 0x02, 0x01, 0x00};
    assert(memcmp(g_out, head, sizeof(head)) == 0);
    for (uint32_t i = sizeof(head); i < g_out_len; ++i) {
        assert(g_out[i] == 0u);
    }
}

static void test_binary_click_and_pointer(void)
{
    setup();
    // CLICK button [count [hold u16]]; hold 0 = random 35..75.
    static const uint8_t click[] = {1u, 2u, 0x64, 0x00};
    frame(KMCMD_OP_CLICK, click, 4u);
    expect_bytes("", 0u);
    drain();
    assert(g_mask_count == 2u && g_mask_hold[0] == 100u && g_mask_time[1] - g_mask_time[0] == 200u);
    static const uint8_t random_hold[] = {2u, 1u, 0x00, 0x00};
    frame(KMCMD_OP_CLICK, random_hold, 4u);
    expect_bytes("", 0u);
    drain();
    assert(g_mask_count == 3u && g_mask_hold[2] >= 35u && g_mask_hold[2] <= 75u);
    static const uint8_t bad[] = {6u};
    EXPECT_FRAME(KMCMD_OP_CLICK, bad, 1u, 0xDE, 0xAD, 0x01, 0x00, 0x61, 0xFF);

    EXPECT_FRAME(KMCMD_OP_SCREEN, NULL, 0u, 0xDE, 0xAD, 0x04, 0x00, 0x64, 0x80, 0x07, 0x38, 0x04);
    EXPECT_FRAME(KMCMD_OP_GETPOS, NULL, 0u, 0xDE, 0xAD, 0x04, 0x00, 0x63, 0xC0, 0x03, 0x1C, 0x02);
    g_obs_follows = true;
    static const uint8_t to[] = {0x0A, 0x00, 0x14, 0x00};  // 10, 20
    frame(KMCMD_OP_MOVETO, to, 4u);
    expect_bytes("", 0u);
    drain();
    EXPECT_FRAME(KMCMD_OP_GETPOS, NULL, 0u, 0xDE, 0xAD, 0x04, 0x00, 0x63, 0x0A, 0x00, 0x14, 0x00);
}

static void test_binary_settings_and_unsupported(void)
{
    setup();
    EXPECT_FRAME(KMCMD_OP_AUTORELEASE, NULL, 0u, 0xDE, 0xAD, 0x04, 0x00, 0x6E, 0x00, 0x00, 0x00,
                 0x00);
    static const uint8_t ms[] = {0xF4, 0x01, 0x00, 0x00};  // 500
    frame(KMCMD_OP_AUTORELEASE, ms, 4u);
    expect_bytes("", 0u);
    EXPECT_FRAME(KMCMD_OP_AUTORELEASE, NULL, 0u, 0xDE, 0xAD, 0x04, 0x00, 0x6E, 0xF4, 0x01, 0x00,
                 0x00);
    expect_line("km.autorelease()", "500\r\n>>> ");
    frame(KMCMD_OP_HEARTBEAT, NULL, 0u);
    expect_bytes("", 0u);
    static const uint8_t one[] = {1u};
    EXPECT_FRAME(KMCMD_OP_HEARTBEAT, one, 1u, 0xDE, 0xAD, 0x01, 0x00, 0x6F, 0xFF);

    // INTERPOLATE: no smoothing in this hardware -- a fixed spread of 0.
    EXPECT_FRAME(KMCMD_OP_INTERPOLATE, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x1F, 0x00);
    static const uint8_t zero[] = {0u};
    EXPECT_FRAME(KMCMD_OP_INTERPOLATE, zero, 1u, 0xDE, 0xAD, 0x01, 0x00, 0x1F, 0x00);
    static const uint8_t fifty[] = {50u};
    EXPECT_FRAME(KMCMD_OP_INTERPOLATE, fifty, 1u, 0xDE, 0xAD, 0x01, 0x00, 0x1F, 0xFF);

    // Keyboard, controller, CONNECT, FLICK, raw XY: rejected.
    static const uint8_t key[] = {4u};
    EXPECT_FRAME(0x20, key, 1u, 0xDE, 0xAD, 0x01, 0x00, 0x20, 0xFF);
    EXPECT_FRAME(0x40, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x40, 0xFF);
    EXPECT_FRAME(0x09, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x09, 0xFF);
    EXPECT_FRAME(0x68, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x68, 0xFF);
    EXPECT_FRAME(0x69, NULL, 0u, 0xDE, 0xAD, 0x01, 0x00, 0x69, 0xFF);
    // A known opcode with the wrong length, and an over-long payload.
    EXPECT_FRAME(KMCMD_OP_MOVE, key, 1u, 0xDE, 0xAD, 0x01, 0x00, 0x18, 0xFF);
    EXPECT_FRAME(KMCMD_OP_MOVE, NULL, KMCMD_FRAME_PAYLOAD_MAX + 1u, 0xDE, 0xAD, 0x01, 0x00, 0x18,
                 0xFF);
    assert(kmcmd_frames() == 15u);
}

// --- pad.* ------------------------------------------------------------------------

static void test_pad_namespace(void)
{
    setup();
    // On a mouse, pad.* is refused and km.* works; MAKCU never sends pad.*.
    expect_line("pad.lx(100)", "ERR\r\n>>> ");
    g_device_class = KMCMD_DEVICE_PAD;
    expect_line("pad.lx(100)", "");
    assert(g_abs_count == 1u && g_abs_masks[0] == 0x01u && g_abs_values[0][KMCMD_PAD_LX] == 100);
    expect_line("pad.lx()", "100\r\n>>> ");
    expect_line("pad.lx(100)", "");  // unchanged: no frame
    assert(g_abs_count == 1u);
    expect_line("pad.hat(9)", "ERR\r\n>>> ");
    expect_line("pad.hat()", "8\r\n>>> ");
    expect_line("pad.lx(40000)", "ERR\r\n>>> ");
    expect_line("pad.btn(3,1)", "");
    drain();
    assert(g_mask_count == 1u && g_mask_writes[0] == 0x04u);
    expect_line("pad.release()", "");
    assert(g_abs_count == 2u && g_abs_masks[1] == 0u);
    expect_line("pad.hold(50)", "");
    assert(g_abs_hold_ms == 50u);
    g_refuse_after = 0u;
    expect_line("pad.ly(5)", "ERR\r\n>>> ");
    assert(strcmp(kmcmd_last_refusal(), "busy") == 0);
    g_refuse_after = 0xFFFFFFFFu;
    expect_line("pad.bogus()", "ERR\r\n>>> ");
    expect_line("km.move(1,1)", "ERR\r\n>>> ");
}

static void test_counters(void)
{
    setup();
    line("km.move(1,1)");
    line("km.left()");
    line("km.bogus()");
    frame(KMCMD_OP_GET_BAUD, NULL, 0u);
    frame(0x20, NULL, 0u);
    assert(kmcmd_accepted() == 3u);
    assert(kmcmd_refused() == 2u);
    assert(kmcmd_frames() == 2u);
}

int main(void)
{
    test_defaults_are_correct_before_init();  // must be first

    test_version_probe();
    test_queries_answer_result_then_prompt();
    test_mutations_are_silent_with_echo_off();
    test_echo_on_echoes_the_line();
    test_errors_are_err();
    test_blank_lines_get_no_reply();
    test_tolerant_parser();
    test_kmbox_and_off_modes();
    test_reply_is_bounded();

    test_button_query_reports_ownership();
    test_button_changes_wait_for_a_free_slot();
    test_click_count_and_hold();
    test_click_on_a_held_button_restores_it();
    test_masks_and_locks();

    test_buttons_stream();
    test_binary_input_stream();

    test_large_move_is_split_and_sums_exactly();
    test_segments_subdivide();
    test_wheel_is_one_notch_per_step();
    test_a_refusing_sink_keeps_the_budget();
    test_refusals_by_device_and_link();

    test_getpos_screen_moveto();
    test_silent_moves_clicks_and_returns();
    test_getpos_without_telemetry_counts_own_motion();

    test_baud();
    test_autorelease_and_heartbeat();

    test_binary_identity_and_versions();
    test_binary_baud_frames();
    test_binary_mouse_commands();
    test_binary_click_and_pointer();
    test_binary_settings_and_unsupported();

    test_pad_namespace();
    test_counters();

    printf("kmcmd_test: all cases passed\n");
    return 0;
}
