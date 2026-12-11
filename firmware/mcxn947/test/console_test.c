// Host test for src/console.c.
//
// The console is one of the two modules design doc section 7 calls "100%
// portable by construction", and this file is what that claim buys: every
// command, the line editor, the overflow path and the bulk load generator run
// here with no board attached.
//
// What is deliberately NOT asserted is the exact prose of any message. The
// assertions are on the counter NAMES and VALUES in `stats`, because those are
// what step 4's gate compares against the FPGA over JTAG; the wording around
// them is free to change.

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "console.h"
#include "kmcmd.h"

#define CAPTURE_MAX 16384

typedef struct {
    char text[CAPTURE_MAX];
    uint32_t length;
    // Bytes the writer will accept before refusing. UINT32_MAX = unlimited.
    uint32_t budget;
} capture_t;

static uint32_t capture_write(void *ctx, const char *data, uint32_t length)
{
    capture_t *c = (capture_t *)ctx;
    uint32_t allowed = length;

    if (c->budget != 0xFFFFFFFFu) {
        allowed = (length < c->budget) ? length : c->budget;
        c->budget -= allowed;
    }
    if (c->length + allowed > CAPTURE_MAX) {
        allowed = CAPTURE_MAX - c->length;
    }
    memcpy(&c->text[c->length], data, allowed);
    c->length += allowed;
    return allowed;
}

static console_stats_t g_stats;
static uint32_t g_stats_calls;

static void capture_stats(void *ctx, console_stats_t *out)
{
    (void)ctx;
    g_stats_calls++;
    *out = g_stats;
}

static capture_t g_capture;

static uint32_t g_cpu1_halts;
static uint32_t g_cpu1_starts;
static uint32_t g_fault_injections;
static fault_injection_t g_last_fault_injection;
static bool g_fault_injection_supported;

static void capture_cpu1_halt(void *ctx)
{
    (void)ctx;
    g_cpu1_halts++;
}

static void capture_cpu1_start(void *ctx)
{
    (void)ctx;
    g_cpu1_starts++;
}

static bool capture_fault_injection(void *ctx, fault_injection_t injection)
{
    (void)ctx;
    g_fault_injections++;
    g_last_fault_injection = injection;
    return g_fault_injection_supported;
}

static void setup(uint32_t budget)
{
    memset(&g_capture, 0, sizeof(g_capture));
    g_capture.budget = budget;
    g_stats_calls = 0u;
    g_cpu1_halts = 0u;
    g_cpu1_starts = 0u;
    g_fault_injections = 0u;
    g_last_fault_injection = FAULT_INJECTION_USAGE;
    g_fault_injection_supported = true;

    const console_ops_t ops = {
        .write = capture_write,
        .stats = capture_stats,
        .cpu1_halt = capture_cpu1_halt,
        .cpu1_start = capture_cpu1_start,
        .fault_inject = capture_fault_injection,
        .ctx = &g_capture,
    };
    console_init(&ops);
}

// Same console, built for a target that has no CPU1 to operate.
static void setup_without_cpu1(uint32_t budget)
{
    memset(&g_capture, 0, sizeof(g_capture));
    g_capture.budget = budget;
    g_stats_calls = 0u;
    g_cpu1_halts = 0u;
    g_cpu1_starts = 0u;

    const console_ops_t ops = {
        .write = capture_write,
        .stats = capture_stats,
        .ctx = &g_capture,
    };
    console_init(&ops);
}

static void feed(const char *s)
{
    console_feed((const uint8_t *)s, (uint32_t)strlen(s));
}

static bool captured(const char *needle)
{
    g_capture.text[g_capture.length] = '\0';
    return strstr(g_capture.text, needle) != NULL;
}

// --- formatting -------------------------------------------------------------

static void test_format_u32(void)
{
    char buffer[11];

    assert(console_format_u32(0u, buffer) == 1u);
    assert(strcmp(buffer, "0") == 0);

    assert(console_format_u32(1u, buffer) == 1u);
    assert(strcmp(buffer, "1") == 0);

    // The counters this formats are cumulative and 32-bit, and link_retire.h
    // says spi_slots wraps mod 2^32 rather than saturating -- so the maximum
    // is a value the console will really be asked to print, not a corner.
    assert(console_format_u32(4294967295u, buffer) == 10u);
    assert(strcmp(buffer, "4294967295") == 0);

    assert(console_format_u32(8049u, buffer) == 4u);
    assert(strcmp(buffer, "8049") == 0);
}

// --- line editing -----------------------------------------------------------

static void test_echo_and_prompt(void)
{
    setup(0xFFFFFFFFu);
    feed("hi");
    assert(captured("hi"));
    // No newline yet, so nothing was dispatched.
    assert(g_stats_calls == 0u);

    feed("\r");
    assert(captured("unknown command"));
    assert(captured("hurra> "));
}

static void test_backspace(void)
{
    setup(0xFFFFFFFFu);
    // "statX", rubbed out, then "s" -> "stats".
    feed("statX\b s\r");
    // A space was typed after the backspace in the line above, so this is
    // "stat s", not "stats" -- assert the *unknown* path, then do it cleanly.
    assert(captured("unknown command"));

    setup(0xFFFFFFFFu);
    feed("statX\bs\r");
    assert(g_stats_calls == 1u);

    // Backspace on an empty line must not underflow the cursor.
    setup(0xFFFFFFFFu);
    feed("\b\b\b\bstats\r");
    assert(g_stats_calls == 1u);

    // DEL (0x7F) is what most terminals actually send.
    setup(0xFFFFFFFFu);
    feed("statsX\x7f\r");
    assert(g_stats_calls == 1u);
}

static void test_crlf_is_one_line(void)
{
    // A terminal sending CRLF must not dispatch twice; the second byte lands
    // on an empty line and re-prompts only.
    setup(0xFFFFFFFFu);
    feed("stats\r\n");
    assert(g_stats_calls == 1u);
}

static void test_control_bytes_are_dropped(void)
{
    // An arrow key is ESC '[' 'A'. The ESC must not become part of a command
    // name; the printable remainder is allowed to, which is why this asserts
    // the unknown path rather than success.
    setup(0xFFFFFFFFu);
    feed("\x1b[Astats\r");
    assert(captured("unknown command"));
    assert(g_stats_calls == 0u);
}

static void test_overflow_is_reported_not_truncated(void)
{
    setup(0xFFFFFFFFu);

    char line[CONSOLE_LINE_MAX + 40u];
    memcpy(line, "stats", 5u);
    memset(&line[5], 'z', sizeof(line) - 6u);
    line[sizeof(line) - 1u] = '\0';
    feed(line);
    feed("\r");

    // The first five characters spell a real command. Acting on the truncated
    // prefix would run it; the console must refuse instead.
    assert(captured("line too long"));
    assert(g_stats_calls == 0u);

    // And it must recover on the next line rather than staying wedged.
    feed("stats\r");
    assert(g_stats_calls == 1u);
}

// --- commands ---------------------------------------------------------------

static void test_stats_reports_every_counter(void)
{
    setup(0xFFFFFFFFu);

    // Distinct values so a mis-wired field shows up as a wrong number rather
    // than as a plausible one.
    g_stats = (console_stats_t){
        .slots = 100u,
        .idle = 101u,
        .deliverable = 102u,
        .bad_sof = 103u,
        .bad_crc = 104u,
        .bad_length = 105u,
        .bad_type = 106u,
        .duplicate = 107u,
        .stale = 108u,
        .sequence_gap = 109u,
        .ring_drop = 110u,
        .isr_entries = 111u,
        .retire_stalls = 112u,
        .daddr_out_of_range = 113u,
        .recoveries = 114u,
        .framing_recoveries = 115u,
        .gap_wait_timeouts = 116u,
        .uptime_ms = 117u,
        .cpu1_boot_count = 118u,
        .cpu1_heartbeat = 119u,
        .snapshot_seq = 120u,
        .snapshot_slot_counter = 121u,
        .snapshot_read_failures = 122u,
        .cpu1_seen_slot_counter = 123u,
        .debug_tx_drop = 124u,
        .reset_srs = 0x00018000u,
        .cpu1_fault_flags = 0xB2100000u,
        .cpu1_fault_cfsr = 0x02108000u,
        .cpu1_fault_hfsr = 0x40000000u,
        .cpu1_fault_mmfar = 0x20001234u,
        .cpu1_fault_bfar = 0x40005678u,
        .cpu1_fault_pc = 0x000c1234u,
        .cpu1_fault_lr = 0x000c5678u,
        .cpu1_alive = true,
        .cpu1_released = true,
        .link_ready = true,
    };
    feed("stats\r");

    // The gate for this step is comparing these against the FPGA's registers,
    // so every one of them has to actually reach the wire.
    assert(captured("slots=100"));
    assert(captured("idle=101"));
    assert(captured("deliverable=102"));
    assert(captured("sof=103"));
    assert(captured("crc=104"));
    assert(captured("len=105"));
    assert(captured("typ=106"));
    assert(captured("dup=107"));
    assert(captured("stale=108"));
    assert(captured("gap=109"));
    assert(captured("ringdrop=110"));
    assert(captured("isr=111"));
    assert(captured("stall=112"));
    assert(captured("daddr=113"));
    assert(captured("recov=114"));
    assert(captured("framing=115"));
    assert(captured("gapto=116"));
    assert(captured("up_ms=117"));
    assert(captured("cpu1 alive"));
    assert(captured("boot=118"));
    assert(captured("heartbeat=119"));
    assert(captured("snapshot_seq=120"));
    assert(captured("snapshot_slots=121"));
    assert(captured("snapshot_fail=122"));
    assert(captured("seen_slots=123"));
    assert(captured("dbgtxdrop=124"));
    assert(captured("reset LOCKUP|CPU1"));
    assert(captured("srs=98304"));
    assert(captured("cpu1 FAULT UsageFault"));
    assert(captured("STKOF|DIVBYZERO"));
    assert(captured("pc=791092"));
    assert(captured("bfar=1073763960"));
    assert(captured("link ready"));
}

static void test_cpu1halt_and_cpu1start_reach_the_callbacks(void)
{
    setup(0xFFFFFFFFu);
    feed("cpu1halt\r");
    assert(g_cpu1_halts == 1u);
    assert(g_cpu1_starts == 0u);
    assert(captured("cpu1 held in reset"));

    // And `stats` must then distinguish "an operator stopped it" from "there
    // is no image to run".
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.cpu1_held_in_reset = true;
    feed("stats\r");
    assert(captured("cpu1 HELD-IN-RESET"));

    feed("cpu1start\r");
    assert(g_cpu1_starts == 1u);
    assert(captured("cpu1 release requested"));
}

// The console must never claim to have done something it could not do. On a
// build with no CPU1 wired up, both commands say so instead of printing a
// success message over a no-op.
static void test_cpu1_commands_report_when_unavailable(void)
{
    setup_without_cpu1(0xFFFFFFFFu);
    feed("cpu1halt\r");
    assert(g_cpu1_halts == 0u);
    assert(captured("no CPU1 on this build"));
}

// A CPU1 that was never released must not read as merely "DOWN". The two are
// different faults with different fixes -- a crashed image versus no image at
// all -- and the whole reason CPU0 now checks before releasing is that the
// second one used to reset the part.
static void test_stats_distinguishes_no_image_from_crashed(void)
{
    setup(0xFFFFFFFFu);
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.cpu1_alive = false;
    g_stats.cpu1_released = false;
    feed("stats\r");
    assert(captured("cpu1 NOT-RELEASED(no image) DOWN"));
}

static void test_stats_reports_cpu1_down(void)
{
    setup(0xFFFFFFFFu);
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.cpu1_boot_count = 7u;
    g_stats.cpu1_heartbeat = 99u;
    g_stats.cpu1_alive = false;
    g_stats.cpu1_released = true;
    feed("stats\r");
    assert(captured("cpu1 DOWN"));
    assert(captured("boot=7"));
    assert(captured("heartbeat=99"));
}

static void test_stats_reports_link_down(void)
{
    setup(0xFFFFFFFFu);
    memset(&g_stats, 0, sizeof(g_stats));
    g_stats.link_ready = false;
    feed("stats\r");
    assert(captured("link DOWN"));
}

static void test_help_and_version(void)
{
    setup(0xFFFFFFFFu);
    feed("help\r");
    assert(captured("stats"));
    assert(captured("flood"));
    assert(captured("fault"));
    assert(captured("HALTS"));

    setup(0xFFFFFFFFu);
    feed("?\r");
    assert(captured("stats"));

    setup(0xFFFFFFFFu);
    feed("version\r");
    assert(captured("mcxn947"));
}

static void test_fault_requires_a_known_explicit_subcommand(void)
{
    setup(0xFFFFFFFFu);
    feed("fault\r");
    assert(g_fault_injections == 0u);
    assert(captured("usage: fault"));

    setup(0xFFFFFFFFu);
    feed("fault mem\r");
    assert(g_fault_injections == 0u);
    assert(captured("usage: fault"));
}

static void test_each_fault_subcommand_routes_to_its_action(void)
{
    static const struct {
        const char *command;
        const char *name;
        fault_injection_t injection;
    } cases[] = {
        {"fault usage\r", "UsageFault", FAULT_INJECTION_USAGE},
        {"fault bus\r", "BusFault", FAULT_INJECTION_BUS},
        {"fault hard\r", "HardFault", FAULT_INJECTION_HARD},
        {"fault stack\r", "stack overflow", FAULT_INJECTION_STACK},
        {"fault fp\r", "FP extended frame", FAULT_INJECTION_FP},
    };

    for (uint32_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        setup(0xFFFFFFFFu);
        feed(cases[i].command);
        assert(g_fault_injections == 1u);
        assert(g_last_fault_injection == cases[i].injection);
        assert(captured("WILL HALT"));
        assert(captured(cases[i].name));
    }
}

static void test_unsupported_fault_is_rejected_visibly(void)
{
    setup(0xFFFFFFFFu);
    g_fault_injection_supported = false;
    feed("fault fp\r");
    assert(g_fault_injections == 1u);
    assert(g_last_fault_injection == FAULT_INJECTION_FP);
    assert(captured("did not trap or is unsupported"));
}

static void test_greet(void)
{
    setup(0xFFFFFFFFu);
    console_greet();
    assert(captured("hurra> "));
}

// --- the bulk load generator ------------------------------------------------

static void test_flood_runs_and_stops(void)
{
    setup(0xFFFFFFFFu);
    assert(!console_flood_active());

    feed("flood\r");
    assert(console_flood_active());
    assert(console_flood_bytes() == 0u);

    console_flood_step();
    const uint32_t after_one = console_flood_bytes();
    assert(after_one > 0u);

    console_flood_step();
    assert(console_flood_bytes() > after_one);

    // Any byte stops it. This is the operator's escape hatch and it must not
    // itself depend on the pipe being drainable.
    feed("x");
    assert(!console_flood_active());
    assert(captured("flood stopped after"));

    // And the console is usable again straight away.
    feed("stats\r");
    assert(g_stats_calls == 1u);
}

static void test_flood_yields_when_the_writer_is_full(void)
{
    // A writer that only ever accepts 10 bytes: the generator must give up
    // within one call rather than spin. An unbounded fill here would starve
    // link_poll(), which is the exact failure the step-4 gate exists to rule
    // out -- so the instrument must not cause it.
    setup(10u);
    feed("flood\r");
    console_flood_step();
    assert(console_flood_bytes() <= 10u);
}

// --- drop accounting --------------------------------------------------------

static void test_short_writes_are_counted(void)
{
    setup(4u);
    assert(console_dropped_bytes() == 0u);

    // `stats` prints far more than four bytes, so the remainder is refused.
    feed("stats\r");
    assert(console_dropped_bytes() > 0u);
}

static void test_flood_shortfall_is_not_a_drop(void)
{
    // A saturated pipe is the flood doing its job, not a lost message. If
    // these were counted, `txdrop` would stop meaning "the host was too slow
    // for something that mattered".
    setup(0xFFFFFFFFu);
    feed("flood\r");
    const uint32_t before = console_dropped_bytes();
    g_capture.budget = 3u;  // refuse almost everything from here on
    console_flood_step();
    assert(console_dropped_bytes() == before);
}

// --- The MAKCU client port ----------------------------------------------------
//
// kmcmd_test.c covers the command set; what is asserted here is the byte
// stream a MAKCU client sees on the client port: no banner, no `hurra> `
// prompt and no character echo of the debug console; MAKCU's own `>>> `
// framing; and DE AD binary frames, which share the stream with text, taken
// whole wherever they appear. Every expectation is exact bytes.

static uint32_t g_km_relatives;
static int32_t g_km_dx;
static uint32_t g_km_masks[16];
static uint32_t g_km_mask_count;

static bool km_relative(void *ctx, int16_t dx, int16_t dy, int16_t wheel, int16_t pan)
{
    (void)ctx;
    (void)dy;
    (void)wheel;
    (void)pan;
    g_km_relatives++;
    g_km_dx += dx;
    return true;
}

static bool km_buttons(void *ctx, uint32_t mask, uint32_t hold_ms)
{
    (void)ctx;
    (void)hold_ms;
    if (g_km_mask_count < 16u) {
        g_km_masks[g_km_mask_count++] = mask;
    }
    return true;
}

static bool km_ready(void *ctx)
{
    (void)ctx;
    return true;
}

static uint32_t g_km_buttons_seen;

static bool km_observe(void *ctx, kmcmd_observation_t *out)
{
    (void)ctx;
    out->buttons = g_km_buttons_seen;
    out->sum_x = 0;
    out->sum_y = 0;
    return true;
}

static capture_t g_client;

static uint32_t client_write(void *ctx, const uint8_t *data, uint32_t length)
{
    return capture_write(ctx, (const char *)data, length);
}

static void setup_with_km(void)
{
    setup(0xFFFFFFFFu);
    g_km_relatives = 0u;
    g_km_dx = 0;
    g_km_mask_count = 0u;
    g_km_buttons_seen = 0u;
    const kmcmd_ops_t km_ops = {
        .relative = km_relative,
        .buttons = km_buttons,
        .physical_mask = NULL,
        .ready = km_ready,
        .observe = km_observe,
        .ctx = NULL,
    };
    kmcmd_init(&km_ops);
    memset(&g_client, 0, sizeof(g_client));
    g_client.budget = 0xFFFFFFFFu;
    const console_client_ops_t client_ops = {
        .write = client_write,
        .ctx = &g_client,
    };
    console_client_init(&client_ops);
}

static void client_feed_bytes(const void *data, uint32_t length)
{
    g_client.length = 0u;
    console_client_feed((const uint8_t *)data, length);
}

static void client_feed(const char *s)
{
    client_feed_bytes(s, (uint32_t)strlen(s));
}

static void expect_client_bytes(const void *bytes, uint32_t n)
{
    if (g_client.length != n || memcmp(g_client.text, bytes, n) != 0) {
        fprintf(stderr, "client: expected %u bytes, got %u:", n, g_client.length);
        for (uint32_t i = 0u; i < g_client.length; ++i) {
            fprintf(stderr, " %02X", (uint8_t)g_client.text[i]);
        }
        fprintf(stderr, "\n");
        assert(false);
    }
}

static void expect_client(const char *s)
{
    expect_client_bytes(s, (uint32_t)strlen(s));
}

static void drain_km(void)
{
    while (kmcmd_pending()) {
        (void)kmcmd_step();
    }
}

// MAKCU out of the box: no mode command, no banner, the documented probe.
static void test_client_port_speaks_makcu_by_default(void)
{
    setup_with_km();
    assert(kmcmd_mode() == KMCMD_MODE_MAKCU);
    client_feed("km.version()\r\n");
    expect_client("km.MAKCU\r\n>>> ");
    client_feed("km.version()\r");
    expect_client("km.MAKCU\r\n>>> ");
    client_feed("km.version()\n");
    expect_client("km.MAKCU\r\n>>> ");
    // Nothing of the debug console leaks onto the client port.
    assert(g_capture.length == 0u);
}

static void test_client_port_framing_and_echo(void)
{
    setup_with_km();
    // Echo off (the default): a mutation is silent, a query is result+prompt,
    // and there is no per-character echo.
    client_feed("km.move(10,0)\r\n");
    expect_client("");
    client_feed("km.left()\r\n");
    expect_client("0\r\n>>> ");
    client_feed("km.nope()\r\n");
    expect_client("ERR\r\n>>> ");
    // Echo on: the line, then the reply.
    client_feed("km.echo(1)\r\n");
    expect_client("km.echo(1)\r\n>>> ");
    client_feed("km.move(5,0)\r\n");
    expect_client("km.move(5,0)\r\n>>> ");
    client_feed("km.left()\r\n");
    expect_client("km.left()\r\n0\r\n>>> ");
    client_feed("km.nope()\r\n");
    expect_client("km.nope()\r\nERR\r\n>>> ");
    client_feed("km.echo(0)\r\n");
    expect_client("");
    drain_km();
    assert(g_km_dx == 15);
}

static void test_client_port_button_query_and_click(void)
{
    setup_with_km();
    client_feed("km.left()\r\n");
    expect_client("0\r\n>>> ");
    g_km_buttons_seen = 0x01u;
    client_feed("km.left()\r\n");
    expect_client("1\r\n>>> ");
    client_feed("km.left(1)\r\nkm.left()\r\n");
    expect_client("3\r\n>>> ");
    drain_km();
    client_feed("km.left()\r\n");
    expect_client("2\r\n>>> ");
    client_feed("km.left(0)\r\nkm.click(2,3,40)\r\n");
    expect_client("");
    drain_km();  // no clock: every press is due at once
    // The pending left release goes out folded into the first press (0x02:
    // left up, right down); the engine restores 0 after each hold.
    assert(g_km_mask_count == 4u);
    assert(g_km_masks[1] == 0x02u && g_km_masks[2] == 0x02u && g_km_masks[3] == 0x02u);
    client_feed("km.click(1,1,6000)\r\n");
    expect_client("ERR\r\n>>> ");
}

// A command split across USB packets is one line.
static void test_client_port_reassembles_split_lines(void)
{
    setup_with_km();
    client_feed("km.ver");
    expect_client("");
    client_feed("sion()\r");
    expect_client("km.MAKCU\r\n>>> ");
    client_feed("\n");
    expect_client("");
}

// The py-lib's 4 Mbaud switch, DE AD 05 00 A5 00 09 3D 00, used to leave the
// '=' (0x3D) of its payload at the start of the next command.
static void test_client_port_baud_switch_frame(void)
{
    setup_with_km();
    static const uint8_t frame[] = {0xDE, 0xAD, 0x05, 0x00, 0xA5, 0x00, 0x09, 0x3D, 0x00};
    client_feed_bytes(frame, sizeof(frame));
    expect_client("");
    assert(kmcmd_baud() == 4000000u);
    client_feed("km.version()\r\n");
    expect_client("km.MAKCU\r\n>>> ");
    client_feed("km.baud()\r\n");
    expect_client("4000000\r\n>>> ");
    // The modern envelope and the A4 query.
    static const uint8_t back[] = {0xDE, 0xAD, 0x04, 0x00, 0xA5, 0x00, 0xC2, 0x01, 0x00};
    client_feed_bytes(back, sizeof(back));
    expect_client("");
    static const uint8_t query[] = {0xDE, 0xAD, 0x00, 0x00, 0xA4};
    static const uint8_t reply[] = {0xDE, 0xAD, 0x04, 0x00, 0xA4, 0x00, 0xC2, 0x01, 0x00};
    client_feed_bytes(query, sizeof(query));
    expect_client_bytes(reply, sizeof(reply));
}

// Frames interleaved with text: before, after and in the middle of a line.
static void test_client_port_frames_interleave_with_text(void)
{
    setup_with_km();
    static const uint8_t stream[] = {
        'k', 'm', '.', 'l', 'e', 'f', 't', '(', ')', '\r', '\n',
        0xDE, 0xAD, 0x00, 0x00, 0x70,                    // API_VERSION
        'k', 'm', '.', 'v', 'e', 'r',                    // a line, interrupted...
        0xDE, 0xAD, 0x04, 0x00, 0x18, 0x07, 0x00, 0x00, 0x00,  // MOVE 7,0 (silent)
        's', 'i', 'o', 'n', '(', ')', '\r', '\n',        // ...and resumed
        0xDE, 0xAD, 0x00, 0x00, 0x20,                    // keyboard: rejected
    };
    static const uint8_t want[] = {
        '0', '\r', '\n', '>', '>', '>', ' ',
        0xDE, 0xAD, 0x04, 0x00, 0x70, 0x01, 0x00, 0x00, 0x00,
        'k', 'm', '.', 'M', 'A', 'K', 'C', 'U', '\r', '\n', '>', '>', '>', ' ',
        0xDE, 0xAD, 0x01, 0x00, 0x20, 0xFF,
    };
    client_feed_bytes(stream, sizeof(stream));
    expect_client_bytes(want, sizeof(want));
    drain_km();
    assert(g_km_dx == 7);

    // The same stream one byte at a time.
    setup_with_km();
    g_client.length = 0u;
    for (uint32_t i = 0u; i < sizeof(stream); ++i) {
        console_client_feed(&stream[i], 1u);
    }
    expect_client_bytes(want, sizeof(want));
}

static void test_client_port_stray_bytes(void)
{
    setup_with_km();
    // A 0xDE that is not a frame is dropped; the byte after it is text.
    static const uint8_t stray[] = {0xDE, 'k', 'm', '.', 'l', 'e', 'f', 't', '(', ')', '\r'};
    client_feed_bytes(stray, sizeof(stray));
    expect_client("0\r\n>>> ");
    // Other control and high bytes are not part of any command.
    static const uint8_t noise[] = {0x00, 0x07, 'k', 'm', 0x80, '.', 'l', 'e', 'f', 't', '(', ')', '\r'};
    client_feed_bytes(noise, sizeof(noise));
    expect_client("0\r\n>>> ");
    // A line longer than the limit is refused, never acted on truncated.
    char longline[KMCMD_LINE_MAX + 20u];
    memset(longline, ' ', sizeof(longline));
    memcpy(longline, "km.move(1,1)", 12u);
    longline[sizeof(longline) - 2u] = ')';
    longline[sizeof(longline) - 1u] = '\r';
    client_feed_bytes(longline, sizeof(longline));
    expect_client("ERR\r\n>>> ");
    assert(!kmcmd_pending());
    // An over-long binary payload is consumed whole and rejected.
    uint8_t big[5u + KMCMD_FRAME_PAYLOAD_MAX + 10u];
    memset(big, 0, sizeof(big));
    const uint32_t len = KMCMD_FRAME_PAYLOAD_MAX + 10u;
    big[0] = 0xDE;
    big[1] = 0xAD;
    big[2] = (uint8_t)len;
    big[3] = (uint8_t)(len >> 8);
    big[4] = 0x18;
    client_feed_bytes(big, sizeof(big));
    static const uint8_t reject[] = {0xDE, 0xAD, 0x01, 0x00, 0x18, 0xFF};
    expect_client_bytes(reject, sizeof(reject));
    client_feed("km.version()\r");
    expect_client("km.MAKCU\r\n>>> ");
}

static void test_client_port_streams_events(void)
{
    setup_with_km();
    client_feed("km.buttons(1)\r\n");
    expect_client("");
    g_km_buttons_seen = 0x02u;
    (void)kmcmd_step();
    g_client.length = 0u;
    console_client_poll();
    expect_client_bytes("km.\x02\r\n", 6u);
}

static void test_client_port_off_mode_and_reset(void)
{
    setup_with_km();
    kmcmd_set_mode(KMCMD_MODE_OFF);
    client_feed("km.version()\r\n");
    expect_client("");
    kmcmd_set_mode(KMCMD_MODE_MAKCU);
    // A partial line from before a close is dropped.
    client_feed("km.move(1,");
    console_client_reset();
    client_feed("km.version()\r");
    expect_client("km.MAKCU\r\n>>> ");
}

static uint32_t g_client_ms;

static uint32_t client_millis(void *ctx)
{
    (void)ctx;
    return g_client_ms;
}

static void setup_with_km_clock(void)
{
    setup_with_km();
    g_client_ms = 0xFFFFFF00u;  // near the wrap, which the timeout must survive
    const console_client_ops_t client_ops = {
        .write = client_write,
        .millis = client_millis,
        .ctx = &g_client,
    };
    console_client_init(&client_ops);
}

// A frame whose header promised more than ever arrived used to keep the port
// in payload mode for good: every later command was counted as its payload.
static void test_client_port_abandons_a_stalled_frame(void)
{
    setup_with_km_clock();
    static const uint8_t query[] = {0xDE, 0xAD, 0x00, 0x00, 0xA4};
    client_feed_bytes(query, sizeof(query));
    uint8_t baud_reply[32];
    const uint32_t baud_reply_length = g_client.length;
    assert(baud_reply_length > 0u && baud_reply_length <= sizeof(baud_reply));
    memcpy(baud_reply, g_client.text, baud_reply_length);

    // 16 bytes declared, 2 sent, then the client goes quiet.
    static const uint8_t truncated[] = {0xDE, 0xAD, 0x10, 0x00, 0x18, 0x01, 0x02};
    client_feed_bytes(truncated, sizeof(truncated));
    expect_client("");
    // Inside the window the frame is still open: these are payload.
    g_client_ms += CONSOLE_CLIENT_FRAME_IDLE_MS - 1u;
    client_feed("km.version()\r");
    expect_client("");
    assert(console_client_abandoned_frames() == 0u);
    // A full window of silence ends it, and the next command is a command.
    g_client_ms += CONSOLE_CLIENT_FRAME_IDLE_MS;
    client_feed("km.version()\r");
    expect_client("km.MAKCU\r\n>>> ");
    assert(console_client_abandoned_frames() == 1u);
    assert(!kmcmd_pending());

    // The poll abandons it too, with no byte needed to notice.
    client_feed_bytes(truncated, sizeof(truncated));
    g_client_ms += CONSOLE_CLIENT_FRAME_IDLE_MS;
    console_client_poll();
    assert(console_client_abandoned_frames() == 2u);
    client_feed_bytes(query, sizeof(query));
    expect_client_bytes(baud_reply, baud_reply_length);

    // An over-long declaration is still consumed while it keeps arriving,
    // and still times out if it stops.
    static const uint8_t huge[] = {0xDE, 0xAD, 0xFF, 0xFF, 0x18};
    client_feed_bytes(huge, sizeof(huge));
    g_client_ms += CONSOLE_CLIENT_FRAME_IDLE_MS;
    client_feed_bytes(query, sizeof(query));
    expect_client_bytes(baud_reply, baud_reply_length);
    assert(console_client_abandoned_frames() == 3u);

    // A frame split across reads inside the window is not affected.
    client_feed_bytes(query, 3u);
    g_client_ms += CONSOLE_CLIENT_FRAME_IDLE_MS - 1u;
    console_client_poll();
    client_feed_bytes(query + 3u, sizeof(query) - 3u);
    expect_client_bytes(baud_reply, baud_reply_length);

    // Closing the port drops an open frame as well.
    client_feed_bytes(truncated, sizeof(truncated));
    console_client_reset();
    assert(console_client_abandoned_frames() == 4u);
    client_feed("km.version()\r");
    expect_client("km.MAKCU\r\n>>> ");
    assert(console_client_abandoned_frames() == 4u);

    // Text has no timeout: a line typed slowly is still one line.
    client_feed("km.ver");
    g_client_ms += 60u * 1000u;
    console_client_poll();
    client_feed("sion()\r");
    expect_client("km.MAKCU\r\n>>> ");
    assert(console_client_abandoned_frames() == 4u);
}

// --- the debug console's side ------------------------------------------------

static void test_kmmode_accepts_each_mode_and_reports_it(void)
{
    setup_with_km();
    feed("kmmode kmbox\r");
    assert(kmcmd_mode() == KMCMD_MODE_KMBOX);
    feed("kmmode off\r");
    assert(kmcmd_mode() == KMCMD_MODE_OFF);
    feed("kmmode makcu\r");
    assert(kmcmd_mode() == KMCMD_MODE_MAKCU);

    // A bare `kmmode` reports the current setting rather than changing it.
    feed("kmmode\r");
    assert(kmcmd_mode() == KMCMD_MODE_MAKCU);
    assert(captured("makcu"));

    // And an unrecognised one must not silently leave the mode as it was while
    // looking like it worked.
    feed("kmmode banana\r");
    assert(kmcmd_mode() == KMCMD_MODE_MAKCU);
    assert(captured("kmmode off|makcu|kmbox"));
}

// km.* lines belong to the client port; on the debug console they are not
// commands, and nothing is injected.
static void test_debug_console_does_not_take_km_lines(void)
{
    setup_with_km();
    feed("km.move(10,0)\r");
    assert(captured("unknown command"));
    assert(!kmcmd_pending());
    assert(g_client.length == 0u);
    feed("stats\r");
    assert(g_stats_calls == 1u);
    feed("help\r");
    assert(captured("kmmode"));
}

static void test_stats_reports_km_counters(void)
{
    setup_with_km();
    client_feed("km.move(1,2)\r");
    client_feed("km.moveto(-1,2)\r");
    static const uint8_t frame[] = {0xDE, 0xAD, 0x00, 0x00, 0xA4};
    client_feed_bytes(frame, sizeof(frame));
    memset(&g_stats, 0, sizeof(g_stats));
    feed("stats\r");
    assert(captured("km_ok=2"));
    assert(captured("km_no=1"));
    assert(captured("km_frames=1"));
    assert(captured("km_baud=115200"));
    assert(captured("km_last=badargs"));
}

static void test_no_provider_is_survivable(void)
{
    // A console bound with no stats provider must answer rather than fault.
    // The zeroed reading is a visibly implausible sample, which is the right
    // failure: every counter at zero on a live link never happens.
    const console_ops_t ops = {
        .write = capture_write,
        .stats = NULL,
        .ctx = &g_capture,
    };
    memset(&g_capture, 0, sizeof(g_capture));
    g_capture.budget = 0xFFFFFFFFu;
    console_init(&ops);
    feed("stats\r");
    assert(captured("slots=0"));
}

int main(void)
{
    test_format_u32();
    test_echo_and_prompt();
    test_backspace();
    test_crlf_is_one_line();
    test_control_bytes_are_dropped();
    test_overflow_is_reported_not_truncated();
    test_stats_reports_every_counter();
    test_stats_reports_cpu1_down();
    test_cpu1halt_and_cpu1start_reach_the_callbacks();
    test_cpu1_commands_report_when_unavailable();
    test_stats_distinguishes_no_image_from_crashed();
    test_stats_reports_link_down();
    test_help_and_version();
    test_fault_requires_a_known_explicit_subcommand();
    test_each_fault_subcommand_routes_to_its_action();
    test_unsupported_fault_is_rejected_visibly();
    test_greet();
    test_flood_runs_and_stops();
    test_flood_yields_when_the_writer_is_full();
    test_short_writes_are_counted();
    test_flood_shortfall_is_not_a_drop();
    test_client_port_speaks_makcu_by_default();
    test_client_port_framing_and_echo();
    test_client_port_button_query_and_click();
    test_client_port_reassembles_split_lines();
    test_client_port_baud_switch_frame();
    test_client_port_frames_interleave_with_text();
    test_client_port_stray_bytes();
    test_client_port_streams_events();
    test_client_port_off_mode_and_reset();
    test_client_port_abandons_a_stalled_frame();
    test_kmmode_accepts_each_mode_and_reports_it();
    test_debug_console_does_not_take_km_lines();
    test_stats_reports_km_counters();
    test_no_provider_is_survivable();

    printf("console_test: all cases passed\n");
    return 0;
}
