// kmcmd.c -- see kmcmd.h for the contract and the spec it follows.
//
// Portable by construction: no MMIO, no TinyUSB, no injection_wire.h. Every
// effect goes through kmcmd_ops_t, so the host test drives exactly this file.

#include "kmcmd.h"

#include <string.h>

// --- state ----------------------------------------------------------------------

static kmcmd_ops_t s_ops;
static kmcmd_mode_t s_mode;  // BSS zero = MAKCU
static bool s_echo;          // BSS zero = off, the V4.036+ default
static uint32_t s_baud;      // 0 = never set: reads as KMCMD_BAUD_DEFAULT

// Injected button mask: what the host asked for, and what was last sent. The
// FPGA's command queue is one deep, so a change is recorded here and sent by
// kmcmd_step() when the slot is free; a busy slot is never an error to a host.
static uint32_t s_buttons;
static uint32_t s_buttons_sent;
// Physical button suppression (lock_m* / *_mask), the same way.
static uint32_t s_physical;
static uint32_t s_physical_sent;

// Pad vector mirror (pad.*).
static int16_t s_abs_values[KMCMD_PAD_CHANNELS];
static uint8_t s_abs_mask;
static bool s_abs_hold_pending;

// Motion budgets.
static int32_t s_pend_x;
static int32_t s_pend_y;
static int32_t s_pend_wheel;
static int32_t s_pend_pan;
static int32_t s_step_cap;

// Click schedule. Every press uses the engine's hold, which restores the mask
// held before it; the next press of a multi-click waits hold + gap (equal).
static uint32_t s_click_bit;
static uint32_t s_click_remaining;
static uint32_t s_click_hold;      // 0 = a fresh random 35..75 ms per press
static uint32_t s_click_next_ms;   // earliest time of the next press
static uint32_t s_click_hold_end;  // when the current press's hold expires
static uint32_t s_click_active;    // the button currently held by a click
static uint32_t s_rand;

// km.silent: move, click, move back.
typedef enum { SILENT_IDLE = 0, SILENT_MOVING, SILENT_CLICKING } silent_phase_t;
static silent_phase_t s_silent_phase;
static int32_t s_silent_dx;
static int32_t s_silent_dy;

// Pointer estimate (getpos/moveto/screen).
static uint32_t s_screen_w;
static uint32_t s_screen_h;
static int32_t s_pos_x;
static int32_t s_pos_y;
static bool s_obs_valid;
static int32_t s_obs_x;
static int32_t s_obs_y;
static uint32_t s_obs_buttons;

// Streams.
static uint8_t s_text_stream;  // km.buttons mode 0..3
static bool s_bin_stream;      // INPUT_STREAM kind 1 / BUTTONS (0x10)
static uint32_t s_stream_text_last;
static uint32_t s_stream_bin_last;
static uint8_t s_events[KMCMD_EVENTS_MAX];
static uint32_t s_events_len;
static bool s_events_overflow;

// km.autorelease.
static uint32_t s_autorelease_ms;
static uint32_t s_last_cmd_ms;

static uint32_t s_accepted;
static uint32_t s_refused;
static uint32_t s_dropped;
static uint32_t s_frames;
static const char *s_last_refusal = "";

// --- small helpers ----------------------------------------------------------------

static bool streq(const char *a, const char *b)
{
    return strcmp(a, b) == 0;
}

static bool is_digit(char c)
{
    return c >= '0' && c <= '9';
}

static bool is_alpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t';
}

static bool is_name_char(char c)
{
    return is_alpha(c) || is_digit(c) || c == '+' || c == '-';
}

static int32_t sat_add32(int32_t a, int32_t b)
{
    const int64_t sum = (int64_t)a + (int64_t)b;
    if (sum > INT32_MAX) {
        return INT32_MAX;
    }
    if (sum < -INT32_MAX) {
        return -INT32_MAX;  // never INT32_MIN: a budget must stay negatable
    }
    return (int32_t)sum;
}

static int32_t abs32(int32_t v)
{
    return v < 0 ? -v : v;
}

static int32_t clamp32(int32_t v, int32_t lo, int32_t hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static uint32_t now_ms(void)
{
    return s_ops.millis != NULL ? s_ops.millis(s_ops.ctx) : 0u;
}

// Wrap-safe "has `at` arrived". Without a clock every timer is due.
static bool due(uint32_t at)
{
    if (s_ops.millis == NULL) {
        return true;
    }
    return (int32_t)(now_ms() - at) >= 0;
}

static uint32_t random_hold(void)
{
    s_rand = s_rand * 1664525u + 1013904223u + now_ms();
    const uint32_t span = KMCMD_CLICK_RANDOM_MAX_MS - KMCMD_CLICK_RANDOM_MIN_MS + 1u;
    return KMCMD_CLICK_RANDOM_MIN_MS + ((s_rand >> 16) % span);
}

static int16_t take(int32_t *budget, int32_t cap)
{
    int32_t step = clamp32(*budget, -cap, cap);
    *budget -= step;
    return (int16_t)step;
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void wr16(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v)
{
    wr16(p, v);
    wr16(p + 2, v >> 16);
}

// --- output buffer --------------------------------------------------------------

typedef struct {
    uint8_t *buf;
    uint32_t size;
    uint32_t len;
} out_t;

static void out_bytes(out_t *o, const void *data, uint32_t n)
{
    const uint8_t *p = (const uint8_t *)data;
    for (uint32_t i = 0u; i < n && o->len < o->size; ++i) {
        o->buf[o->len++] = p[i];
    }
}

static void out_str(out_t *o, const char *s)
{
    out_bytes(o, s, (uint32_t)strlen(s));
}

// Decimal into a small string buffer.
static void fmt_i32(char *buf, int32_t value)
{
    char tmp[12];
    uint32_t n = 0u;
    uint32_t mag = value < 0 ? (uint32_t)(-(int64_t)value) : (uint32_t)value;
    do {
        tmp[n++] = (char)('0' + (mag % 10u));
        mag /= 10u;
    } while (mag != 0u);
    uint32_t at = 0u;
    if (value < 0) {
        buf[at++] = '-';
    }
    while (n != 0u) {
        buf[at++] = tmp[--n];
    }
    buf[at] = '\0';
}

// --- the sink and its gates ---------------------------------------------------

static bool sink_ready(void)
{
    return s_ops.ready != NULL && s_ops.ready(s_ops.ctx);
}

static kmcmd_device_class_t device_class(void)
{
    return s_ops.device_class != NULL ? s_ops.device_class(s_ops.ctx) : KMCMD_DEVICE_UNKNOWN;
}

// Why a command that needs `op` cannot be honoured now, or NULL. km.* needs a
// mouse and pad.* a pad; UNKNOWN falls through to `ready`.
static const char *sink_blocked(bool op_present, bool wants_pad)
{
    if (!op_present) {
        return "nosink";
    }
    const kmcmd_device_class_t cls = device_class();
    if (cls == KMCMD_DEVICE_PAD && !wants_pad) {
        return "nomouse";
    }
    if (cls == KMCMD_DEVICE_MOUSE && wants_pad) {
        return "nopad";
    }
    if (cls == KMCMD_DEVICE_NONE) {
        return wants_pad ? "nopad" : "nomouse";
    }
    if (!sink_ready()) {
        return "notready";
    }
    return NULL;
}

// --- observation, pointer estimate, streams -------------------------------------

static bool click_hold_running(void)
{
    return s_click_active != 0u && !due(s_click_hold_end);
}

// What software holds right now: the requested mask plus a click's press.
static uint32_t injected_now(void)
{
    return s_buttons | (click_hold_running() ? s_click_active : 0u);
}

static void clamp_pos(void)
{
    s_pos_x = clamp32(s_pos_x, 0, (int32_t)s_screen_w - 1);
    s_pos_y = clamp32(s_pos_y, 0, (int32_t)s_screen_h - 1);
}

static void observe(void)
{
    kmcmd_observation_t o;
    if (s_ops.observe == NULL || !s_ops.observe(s_ops.ctx, &o)) {
        s_obs_valid = false;
        s_obs_buttons = 0u;
        return;
    }
    if (s_obs_valid) {
        s_pos_x += (int32_t)((uint32_t)o.sum_x - (uint32_t)s_obs_x);
        s_pos_y += (int32_t)((uint32_t)o.sum_y - (uint32_t)s_obs_y);
        clamp_pos();
    }
    s_obs_x = o.sum_x;
    s_obs_y = o.sum_y;
    s_obs_buttons = o.buttons;
    s_obs_valid = true;
}

// The physical buttons, as far as the forwarded reports show them: a button
// that is injected or masked is invisible (see kmcmd.h).
static uint32_t physical_now(void)
{
    const uint32_t hidden = s_buttons_sent | (click_hold_running() ? s_click_active : 0u) |
                            s_physical_sent;
    return s_obs_buttons & ~hidden & 0x1Fu;
}

static void event_push(const uint8_t *data, uint32_t n)
{
    if (s_events_len + n > KMCMD_EVENTS_MAX) {
        s_events_overflow = true;
        s_dropped++;
        return;
    }
    memcpy(&s_events[s_events_len], data, n);
    s_events_len += n;
}

static void stream_events(void)
{
    const uint32_t phys = physical_now();

    if (s_text_stream != 0u && phys != s_stream_text_last) {
        s_stream_text_last = phys;
        if (s_text_stream == 3u) {
            const uint8_t b = (uint8_t)phys;
            event_push(&b, 1u);
        } else {
            const uint8_t rec[6] = {'k', 'm', '.', (uint8_t)phys, '\r', '\n'};
            event_push(rec, sizeof(rec));
        }
    }

    if (s_bin_stream) {
        if (s_events_overflow && s_events_len + 8u <= KMCMD_EVENTS_MAX) {
            const uint8_t rec[8] = {0xDE, 0xAD, 0x03, 0x00, KMCMD_OP_INPUT_CHANGE, 1u, 0xFF, 0xFF};
            event_push(rec, sizeof(rec));
            s_events_overflow = false;
        }
        const uint32_t changed = phys ^ s_stream_bin_last;
        for (uint32_t id = 0u; id < 5u; ++id) {
            if ((changed & (1u << id)) == 0u) {
                continue;
            }
            const uint8_t rec[8] = {0xDE, 0xAD, 0x03, 0x00, KMCMD_OP_INPUT_CHANGE, 1u,
                                    (uint8_t)id, (uint8_t)((phys >> id) & 1u)};
            event_push(rec, sizeof(rec));
        }
        s_stream_bin_last = phys;
    }
}

// --- operations shared by the text and binary front ends ---------------------------
//
// Each returns NULL on success or a refusal token.

static const char *op_move(int32_t x, int32_t y, int32_t segments)
{
    const char *blocked = sink_blocked(s_ops.relative != NULL, false);
    if (blocked != NULL) {
        return blocked;
    }
    s_pend_x = sat_add32(s_pend_x, x);
    s_pend_y = sat_add32(s_pend_y, y);
    // A segment count is honoured as a minimum number of steps. Bezier control
    // points are accepted and ignored, as V4.039+ does.
    int32_t cap = KMCMD_STEP_MAX;
    if (segments > 1) {
        if (segments > (int32_t)KMCMD_SEGMENTS_MAX) {
            segments = (int32_t)KMCMD_SEGMENTS_MAX;
        }
        const int32_t widest = abs32(x) > abs32(y) ? abs32(x) : abs32(y);
        int32_t per = widest / segments;
        if (per < 1) {
            per = 1;
        }
        if (per < cap) {
            cap = per;
        }
    }
    s_step_cap = cap;
    return NULL;
}

static const char *op_wheel(int32_t delta, bool pan)
{
    const char *blocked = sink_blocked(s_ops.relative != NULL, false);
    if (blocked != NULL) {
        return blocked;
    }
    if (pan) {
        s_pend_pan = sat_add32(s_pend_pan, delta);
    } else {
        s_pend_wheel = sat_add32(s_pend_wheel, delta);
    }
    return NULL;
}

// km.left(state) etc: 0 release, 1 press, 2 legacy silent release (forget the
// press without sending a release).
static const char *op_button(uint32_t bit, int32_t state)
{
    if (state < 0 || state > 2) {
        return "badstate";
    }
    const char *blocked = sink_blocked(s_ops.buttons != NULL, false);
    if (blocked != NULL) {
        return blocked;
    }
    if (state == 1) {
        s_buttons |= bit;
    } else {
        s_buttons &= ~bit;
        if (state == 2) {
            s_buttons_sent &= ~bit;
        }
    }
    return NULL;
}

static const char *op_click(int32_t button, int32_t count, int32_t hold, bool hold_zero_random)
{
    if (button < 1 || button > 5) {
        return "nobutton";
    }
    if (count < 1 || count > (int32_t)KMCMD_CLICK_COUNT_MAX) {
        return "badcount";
    }
    if (hold == 0 && hold_zero_random) {
        hold = -1;
    }
    if (hold != -1 && (hold < 1 || hold > (int32_t)KMCMD_CLICK_HOLD_MAX_MS)) {
        return "badhold";
    }
    const char *blocked = sink_blocked(s_ops.buttons != NULL, false);
    if (blocked != NULL) {
        return blocked;
    }
    // A new click replaces one still running; its first press waits for the
    // current hold to end so the engine's restore cannot cut it short.
    s_click_bit = 1u << (uint32_t)(button - 1);
    s_click_remaining = (uint32_t)count;
    s_click_hold = hold < 0 ? 0u : (uint32_t)hold;
    if (!click_hold_running()) {
        s_click_next_ms = now_ms();
    }
    return NULL;
}

static const char *op_lock_button(uint32_t bit, int32_t state)
{
    if (state != 0 && state != 1) {
        return "badstate";
    }
    const char *blocked = sink_blocked(s_ops.physical_mask != NULL, false);
    if (blocked != NULL) {
        return blocked;
    }
    if (state == 1) {
        s_physical |= bit;
    } else {
        s_physical &= ~bit;
    }
    return NULL;
}

// Axis/wheel locks: there is no motion mask in the FPGA. Turning one OFF is
// what it already is, so that is accepted; turning one on is not possible.
static const char *op_lock_axis(int32_t state)
{
    if (state == 0) {
        return NULL;
    }
    return state == 1 ? "noaxismask" : "badstate";
}

static uint32_t button_owner(uint32_t bit)
{
    observe();
    uint32_t value = 0u;
    if ((physical_now() & bit) != 0u) {
        value |= 1u;
    }
    if ((injected_now() & bit) != 0u) {
        value |= 2u;
    }
    return value;
}

static const char *op_moveto(int32_t x, int32_t y)
{
    if (x < 0 || y < 0 || x > (int32_t)KMCMD_MOVETO_MAX || y > (int32_t)KMCMD_MOVETO_MAX) {
        return "badargs";
    }
    observe();
    x = clamp32(x, 0, (int32_t)s_screen_w - 1);
    y = clamp32(y, 0, (int32_t)s_screen_h - 1);
    // Relative to where the pointer will be once the queued budget lands.
    return op_move(x - (s_pos_x + s_pend_x), y - (s_pos_y + s_pend_y), 0);
}

static const char *op_screen(int32_t w, int32_t h)
{
    if (w < 1 || h < 1 || w > (int32_t)KMCMD_SCREEN_MAX || h > (int32_t)KMCMD_SCREEN_MAX) {
        return "badargs";
    }
    s_screen_w = (uint32_t)w;
    s_screen_h = (uint32_t)h;
    s_pos_x = w / 2;
    s_pos_y = h / 2;
    return NULL;
}

static const char *op_silent(int32_t x, int32_t y)
{
    const char *blocked = sink_blocked(s_ops.relative != NULL && s_ops.buttons != NULL, false);
    if (blocked != NULL) {
        return blocked;
    }
    const int32_t before_x = s_pend_x;
    const int32_t before_y = s_pend_y;
    const char *refused = op_moveto(x, y);
    if (refused != NULL) {
        return refused;
    }
    s_silent_dx = s_pend_x - before_x;
    s_silent_dy = s_pend_y - before_y;
    s_silent_phase = SILENT_MOVING;
    return NULL;
}

static const char *op_baud(uint32_t rate)
{
    if (rate == 0u) {
        rate = KMCMD_BAUD_DEFAULT;
    }
    if (rate != KMCMD_BAUD_DEFAULT && rate != KMCMD_BAUD_FAST) {
        return "badbaud";
    }
    s_baud = rate;
    return NULL;
}

static const char *op_autorelease(int32_t ms)
{
    if (ms < 0 || ms > (int32_t)KMCMD_AUTORELEASE_MAX_MS) {
        return "badargs";
    }
    s_autorelease_ms = (uint32_t)ms;
    s_last_cmd_ms = now_ms();
    return NULL;
}

static void set_bin_stream(bool on)
{
    // "Each enable starts from released/zero."
    if (on && !s_bin_stream) {
        s_stream_bin_last = 0u;
    }
    s_bin_stream = on;
}

// --- text parsing -----------------------------------------------------------------

#define ARGS_MAX 8u
#define NAME_MAX 24u
#define WORD_MAX 16u

typedef enum { NS_KM = 0, NS_PAD } namespace_t;

typedef struct {
    namespace_t ns;
    char name[NAME_MAX];
    int32_t args[ARGS_MAX];
    uint32_t count;
    char word[WORD_MAX];  // the first argument, when it was a word (stream(mouse))
    bool first_is_word;
    bool bad_args;        // unparsable or too many arguments
} call_t;

typedef enum { PARSE_EMPTY = 0, PARSE_OK, PARSE_BAD } parse_t;

static parse_t parse_call(const char *line, call_t *call)
{
    memset(call, 0, sizeof(*call));
    const char *p = line;
    while (is_space(*p)) {
        p++;
    }
    if (*p == '\0' || (p[0] == ')' && p[1] == '\0')) {
        return PARSE_EMPTY;
    }
    if (strncmp(p, "km.", 3) == 0) {
        p += 3;
    } else if (strncmp(p, "pad.", 4) == 0) {
        call->ns = NS_PAD;
        p += 4;
    } else if (*p == '.') {
        p += 1;
    }
    uint32_t n = 0u;
    while (is_name_char(*p)) {
        if (n + 1u >= NAME_MAX) {
            return PARSE_BAD;
        }
        call->name[n++] = *p++;
    }
    call->name[n] = '\0';
    while (is_space(*p)) {
        p++;
    }
    if (n == 0u || *p != '(') {
        return PARSE_BAD;
    }
    p++;

    // Arguments up to ')' or the end of the line (a missing ')' is closed).
    bool expect_arg = true;
    for (;;) {
        while (is_space(*p)) {
            p++;
        }
        if (*p == ')' || *p == '\0') {
            break;
        }
        if (*p == ',') {
            if (expect_arg && call->count != 0u) {
                call->bad_args = true;  // an empty middle argument
            }
            expect_arg = true;
            p++;
            continue;
        }
        if (!expect_arg || call->count >= ARGS_MAX) {
            call->bad_args = true;
            break;
        }
        expect_arg = false;
        if (*p == '"') {
            // A quoted string (km.string). Taken as a word; no command here
            // accepts one.
            p++;
            while (*p != '\0' && *p != '"') {
                p++;
            }
            if (*p == '"') {
                p++;
            }
            if (call->count == 0u) {
                call->first_is_word = true;
            }
            call->count++;
            continue;
        }
        if (is_alpha(*p)) {
            uint32_t w = 0u;
            while (is_alpha(*p) || is_digit(*p)) {
                if (w + 1u < WORD_MAX && call->count == 0u) {
                    call->word[w++] = *p;
                }
                p++;
            }
            if (call->count == 0u) {
                call->word[w] = '\0';
                call->first_is_word = true;
            } else {
                call->bad_args = true;
            }
            call->count++;
            continue;
        }
        bool neg = false;
        if (*p == '+' || *p == '-') {
            neg = (*p == '-');
            p++;
        }
        if (!is_digit(*p)) {
            call->bad_args = true;
            break;
        }
        int64_t v = 0;
        while (is_digit(*p)) {
            if (v < 10000000000LL) {
                v = v * 10 + (*p - '0');
            }
            p++;
        }
        if (*p == '.') {  // decimals are truncated
            p++;
            while (is_digit(*p)) {
                p++;
            }
        }
        if (neg) {
            v = -v;
        }
        if (v > INT32_MAX) {
            v = INT32_MAX;
        } else if (v < -INT32_MAX) {
            v = -INT32_MAX;
        }
        call->args[call->count++] = (int32_t)v;
    }
    return PARSE_OK;
}

// --- text dispatch ------------------------------------------------------------------

typedef enum { R_NONE = 0, R_OK, R_VALUE, R_ERR } result_t;

typedef struct {
    char value[48];
    const char *reason;
} reply_t;

static result_t ok_or_err(reply_t *r, const char *refusal)
{
    if (refusal != NULL) {
        r->reason = refusal;
        return R_ERR;
    }
    return R_OK;
}

static result_t value_i32(reply_t *r, int32_t v)
{
    fmt_i32(r->value, v);
    return R_VALUE;
}

static result_t err(reply_t *r, const char *reason)
{
    r->reason = reason;
    return R_ERR;
}

static bool all_numeric(const call_t *c)
{
    return !c->bad_args && !c->first_is_word;
}

static bool in_i16(int32_t v)
{
    return v >= -32768 && v <= 32767;
}

static uint32_t button_bit(const char *name)
{
    static const struct {
        const char *name;
        uint32_t bit;
    } table[] = {
        {"left", KMCMD_BUTTON_LEFT},   {"right", KMCMD_BUTTON_RIGHT}, {"middle", KMCMD_BUTTON_MIDDLE},
        {"side1", KMCMD_BUTTON_SIDE1}, {"side2", KMCMD_BUTTON_SIDE2}, {"ms1", KMCMD_BUTTON_SIDE1},
        {"ms2", KMCMD_BUTTON_SIDE2},
    };
    for (uint32_t i = 0u; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (streq(name, table[i].name)) {
            return table[i].bit;
        }
    }
    return 0u;
}

static uint32_t mask_bit(const char *name)
{
    static const struct {
        const char *name;
        uint32_t bit;
    } table[] = {
        {"left_mask", KMCMD_BUTTON_LEFT},   {"right_mask", KMCMD_BUTTON_RIGHT},
        {"middle_mask", KMCMD_BUTTON_MIDDLE}, {"side1_mask", KMCMD_BUTTON_SIDE1},
        {"side2_mask", KMCMD_BUTTON_SIDE2}, {"lock_ml", KMCMD_BUTTON_LEFT},
        {"lock_mr", KMCMD_BUTTON_RIGHT},    {"lock_mm", KMCMD_BUTTON_MIDDLE},
        {"lock_ms1", KMCMD_BUTTON_SIDE1},   {"lock_ms2", KMCMD_BUTTON_SIDE2},
    };
    for (uint32_t i = 0u; i < sizeof(table) / sizeof(table[0]); ++i) {
        if (streq(name, table[i].name)) {
            return table[i].bit;
        }
    }
    return 0u;
}

static bool is_axis_lock(const char *name)
{
    static const char *const names[] = {"lock_mx",  "lock_my",  "lock_mw",  "lock_mx+", "lock_mx-",
                                        "lock_my+", "lock_my-", "lock_mw+", "lock_mw-"};
    for (uint32_t i = 0u; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (streq(name, names[i])) {
            return true;
        }
    }
    return false;
}

// --- pad.* (this device's own extension) -------------------------------------

static void resolve_pad_hold(void)
{
    if (!s_abs_hold_pending) {
        return;
    }
    if (s_ops.absolute_hold_active != NULL && s_ops.absolute_hold_active(s_ops.ctx)) {
        return;
    }
    s_abs_mask = 0u;
    s_abs_hold_pending = false;
}

// Send the pad vector, or roll it back. The vector is a held state the FPGA
// needs exactly once, so a busy slot is reported rather than deferred.
static const char *send_absolute(uint8_t previous_mask,
                                 const int16_t previous_values[KMCMD_PAD_CHANNELS], bool force)
{
    if (!force && !s_abs_hold_pending && s_abs_mask == previous_mask &&
        memcmp(s_abs_values, previous_values, sizeof(s_abs_values)) == 0) {
        return NULL;
    }
    const bool expect_hold = s_abs_hold_pending && s_abs_mask != 0u;
    if (s_ops.absolute == NULL ||
        !s_ops.absolute(s_ops.ctx, s_abs_mask, s_abs_values, expect_hold)) {
        s_abs_mask = previous_mask;
        memcpy(s_abs_values, previous_values, sizeof(s_abs_values));
        s_dropped++;
        return "busy";
    }
    s_abs_hold_pending = false;
    return NULL;
}

static int32_t pad_channel(const char *name)
{
    static const char *const names[] = {"lx", "ly", "rx", "ry", "lt", "rt"};
    for (uint32_t i = 0u; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (streq(name, names[i])) {
            return (int32_t)i;
        }
    }
    return -1;
}

static result_t dispatch_pad(const call_t *c, reply_t *r)
{
    if (!all_numeric(c)) {
        return err(r, "badargs");
    }
    const int32_t *a = c->args;
    const int32_t channel = pad_channel(c->name);
    const bool hat = streq(c->name, "hat");

    if (channel >= 0 || hat) {
        resolve_pad_hold();
        const uint32_t ch = hat ? (uint32_t)KMCMD_PAD_HAT : (uint32_t)channel;
        if (c->count == 0u) {
            const bool held = (s_abs_mask & (1u << ch)) != 0u;
            return value_i32(r, held ? s_abs_values[ch] : (hat ? KMCMD_PAD_HAT_NULL : 0));
        }
        if (hat ? (a[0] < 0 || a[0] > KMCMD_PAD_HAT_NULL) : !in_i16(a[0])) {
            return err(r, hat ? "badstate" : "badargs");
        }
        const char *blocked = sink_blocked(s_ops.absolute != NULL, true);
        if (blocked != NULL) {
            return err(r, blocked);
        }
        const uint8_t previous_mask = s_abs_mask;
        int16_t previous_values[KMCMD_PAD_CHANNELS];
        memcpy(previous_values, s_abs_values, sizeof(previous_values));
        s_abs_mask |= (uint8_t)(1u << ch);
        s_abs_values[ch] = (int16_t)a[0];
        return ok_or_err(r, send_absolute(previous_mask, previous_values, false));
    }
    if (streq(c->name, "btn")) {
        if (c->count < 2u) {
            return err(r, "badargs");
        }
        if (a[0] < 1 || a[0] > 32) {
            return err(r, "nobutton");
        }
        if (a[1] != 0 && a[1] != 1) {
            return err(r, "badstate");
        }
        const char *blocked = sink_blocked(s_ops.buttons != NULL, true);
        if (blocked != NULL) {
            return err(r, blocked);
        }
        const uint32_t bit = 1u << (uint32_t)(a[0] - 1);
        s_buttons = a[1] == 1 ? (s_buttons | bit) : (s_buttons & ~bit);
        return R_OK;
    }
    if (streq(c->name, "release")) {
        resolve_pad_hold();
        const char *blocked = sink_blocked(s_ops.absolute != NULL, true);
        if (blocked != NULL) {
            return err(r, blocked);
        }
        const uint8_t previous_mask = s_abs_mask;
        int16_t previous_values[KMCMD_PAD_CHANNELS];
        memcpy(previous_values, s_abs_values, sizeof(previous_values));
        s_abs_mask = 0u;
        // Always sent: a release is what a host repeats to get unstuck.
        return ok_or_err(r, send_absolute(previous_mask, previous_values, true));
    }
    if (streq(c->name, "hold")) {
        resolve_pad_hold();
        if (c->count < 1u || a[0] < 1) {
            return err(r, "badargs");
        }
        const char *blocked = sink_blocked(s_ops.absolute_hold != NULL, true);
        if (blocked != NULL) {
            return err(r, blocked);
        }
        if (!s_ops.absolute_hold(s_ops.ctx, (uint32_t)a[0])) {
            s_dropped++;
            return err(r, "busy");
        }
        if (s_ops.absolute_hold_active == NULL) {
            s_abs_mask = 0u;
        }
        s_abs_hold_pending = true;
        return R_OK;
    }
    return err(r, "unknown");
}

// --- km.* -------------------------------------------------------------------------

static result_t dispatch_km(const call_t *c, reply_t *r, bool *never_echo)
{
    const char *name = c->name;
    const int32_t *a = c->args;
    const uint32_t n = c->count;

    if (streq(name, "version")) {
        *never_echo = true;
        strcpy(r->value, "km.MAKCU");
        return R_VALUE;
    }

    // km.stream(kind[,enabled]) takes a word.
    if (streq(name, "stream")) {
        if (n < 1u || n > 2u || c->bad_args) {
            return err(r, "badargs");
        }
        const bool mouse = c->first_is_word ? streq(c->word, "mouse") : (a[0] == 1);
        if (!mouse) {
            return err(r, "nostream");  // keyboard/controller streams: no such input here
        }
        if (n == 1u) {
            return value_i32(r, s_bin_stream ? 1 : 0);
        }
        if (a[1] != 0 && a[1] != 1) {
            return err(r, "badstate");
        }
        set_bin_stream(a[1] == 1);
        return R_OK;
    }

    if (!all_numeric(c)) {
        return err(r, "badargs");
    }

    if (streq(name, "move") || streq(name, "move_now")) {
        if (n < 2u || !in_i16(a[0]) || !in_i16(a[1])) {
            return err(r, "badargs");
        }
        return ok_or_err(r, op_move(a[0], a[1], n >= 3u ? a[2] : 0));
    }
    if (streq(name, "wheel") || streq(name, "pan") || streq(name, "tilt")) {
        // pan/tilt are V3 names this device keeps (it has the axis); V4.122
        // dropped them from its table.
        const bool pan = !streq(name, "wheel");
        if (n == 0u) {
            return pan ? value_i32(r, s_pend_pan) : err(r, "badargs");
        }
        if (!in_i16(a[0])) {
            return err(r, "badargs");
        }
        return ok_or_err(r, op_wheel(a[0], pan));
    }
    const uint32_t bit = button_bit(name);
    if (bit != 0u) {
        if (n == 0u) {
            return value_i32(r, (int32_t)button_owner(bit));
        }
        return ok_or_err(r, op_button(bit, a[0]));
    }
    if (streq(name, "click")) {
        if (n < 1u) {
            return err(r, "badargs");
        }
        return ok_or_err(r, op_click(a[0], n >= 2u ? a[1] : 1, n >= 3u ? a[2] : -1, false));
    }
    const uint32_t mbit = mask_bit(name);
    if (mbit != 0u) {
        if (n == 0u) {
            return value_i32(r, (s_physical & mbit) != 0u ? 1 : 0);
        }
        return ok_or_err(r, op_lock_button(mbit, a[0]));
    }
    if (is_axis_lock(name)) {
        if (n == 0u) {
            return value_i32(r, 0);
        }
        return ok_or_err(r, op_lock_axis(a[0]));
    }
    if (streq(name, "move_mask") || streq(name, "wheel_mask")) {
        // Physical motion masking is not in the FPGA: only all-zero is true.
        const uint32_t want = streq(name, "move_mask") ? 4u : 2u;
        if (n != want) {
            return err(r, "badargs");
        }
        for (uint32_t i = 0u; i < n; ++i) {
            if (a[i] != 0) {
                return err(r, a[i] == 1 ? "noaxismask" : "badstate");
            }
        }
        return R_OK;
    }
    if (streq(name, "moveto")) {
        if (n < 2u) {
            return err(r, "badargs");
        }
        return ok_or_err(r, op_moveto(a[0], a[1]));
    }
    if (streq(name, "getpos")) {
        observe();
        strcpy(r->value, "km.getpos(");
        fmt_i32(r->value + strlen(r->value), s_pos_x);
        strcat(r->value, ",");
        fmt_i32(r->value + strlen(r->value), s_pos_y);
        strcat(r->value, ")");
        return R_VALUE;
    }
    if (streq(name, "screen")) {
        if (n == 0u) {
            strcpy(r->value, "km.screen(");
            fmt_i32(r->value + strlen(r->value), (int32_t)s_screen_w);
            strcat(r->value, ",");
            fmt_i32(r->value + strlen(r->value), (int32_t)s_screen_h);
            strcat(r->value, ")");
            return R_VALUE;
        }
        if (n < 2u) {
            return err(r, "badargs");
        }
        return ok_or_err(r, op_screen(a[0], a[1]));
    }
    if (streq(name, "silent")) {
        if (n < 2u) {
            return err(r, "badargs");
        }
        return ok_or_err(r, op_silent(a[0], a[1]));
    }
    if (streq(name, "moving")) {
        return value_i32(r, (s_pend_x != 0 || s_pend_y != 0 || s_silent_phase != SILENT_IDLE) ? 1 : 0);
    }
    if (streq(name, "echo")) {
        if (n == 0u) {
            return value_i32(r, s_echo ? 1 : 0);
        }
        if (a[0] != 0 && a[0] != 1) {
            return err(r, "badstate");
        }
        s_echo = (a[0] == 1);
        return R_OK;
    }
    if (streq(name, "baud")) {
        if (n == 0u) {
            return value_i32(r, (int32_t)kmcmd_baud());
        }
        return ok_or_err(r, a[0] < 0 ? "badbaud" : op_baud((uint32_t)a[0]));
    }
    if (streq(name, "buttons")) {
        if (n == 0u) {
            return value_i32(r, s_text_stream);
        }
        if (a[0] < 0 || a[0] > 3) {
            return err(r, "badstate");
        }
        if (s_text_stream == 0u && a[0] != 0) {
            s_stream_text_last = 0u;  // the first change is reported from released
        }
        s_text_stream = (uint8_t)a[0];  // the period argument is accepted and ignored
        return R_OK;
    }
    if (streq(name, "autorelease")) {
        if (n == 0u) {
            return value_i32(r, (int32_t)s_autorelease_ms);
        }
        return ok_or_err(r, op_autorelease(a[0]));
    }
    if (streq(name, "heartbeat")) {
        return n == 0u ? R_OK : err(r, "badargs");  // the timer restart is done for every line
    }
    if (streq(name, "api_version")) {
        return value_i32(r, (int32_t)KMCMD_API_VERSION);
    }
    // Everything else -- keyboard, controller, km.device, km.serial/info/help,
    // km.catch_*, km.flick, raw XY -- is unsupported on this hardware.
    return err(r, "unsupported");
}

uint32_t kmcmd_line(const char *line, uint8_t *out, uint32_t out_size)
{
    if (s_mode == KMCMD_MODE_OFF) {
        return 0u;
    }
    out_t o = {out, out_size, 0u};
    call_t call;
    reply_t reply;
    memset(&reply, 0, sizeof(reply));
    bool never_echo = false;
    result_t result;

    const parse_t parsed = parse_call(line, &call);
    if (parsed == PARSE_EMPTY) {
        return 0u;
    }
    s_last_cmd_ms = now_ms();  // any command restarts km.autorelease
    if (parsed == PARSE_BAD) {
        result = err(&reply, "syntax");
    } else if (call.ns == NS_PAD) {
        result = dispatch_pad(&call, &reply);
    } else {
        result = dispatch_km(&call, &reply, &never_echo);
    }

    if (result == R_ERR) {
        s_refused++;
        s_last_refusal = reply.reason != NULL ? reply.reason : "error";
    } else {
        s_accepted++;
    }

    const bool makcu = (s_mode == KMCMD_MODE_MAKCU);
    const bool echo = makcu && s_echo && !never_echo;
    if (echo) {
        // The line as received, less the blanks the parser ignored.
        const char *start = line;
        while (is_space(*start)) {
            start++;
        }
        uint32_t len = (uint32_t)strlen(start);
        while (len != 0u && is_space(start[len - 1u])) {
            len--;
        }
        out_bytes(&o, start, len);
        out_str(&o, "\r\n");
    }
    switch (result) {
    case R_VALUE:
        out_str(&o, reply.value);
        out_str(&o, "\r\n");
        break;
    case R_ERR:
        out_str(&o, "ERR\r\n");
        break;
    default:
        break;
    }
    if (makcu && (result != R_OK || echo)) {
        out_str(&o, ">>> ");
    }
    return o.len;
}

// --- binary dispatch --------------------------------------------------------------

uint32_t kmcmd_frame_payload_length(uint8_t cmd, uint16_t declared)
{
    // The V3 AIO baud frames count CMD in LEN (DE AD 05 00 A5 <u32>). Since
    // V4.039 the fixed payload is read whatever LEN says, and an over-long V3
    // declaration is consumed in full.
    if (cmd == KMCMD_OP_SET_BAUD) {
        return declared > 5u ? (uint32_t)declared - 1u : 4u;
    }
    if (cmd == KMCMD_OP_GET_BAUD) {
        return declared > 1u ? (uint32_t)declared - 1u : 0u;
    }
    return declared;
}

static uint32_t frame_reply(out_t *o, uint8_t cmd, const uint8_t *data, uint32_t n)
{
    const uint8_t head[5] = {0xDE, 0xAD, (uint8_t)n, (uint8_t)(n >> 8), cmd};
    out_bytes(o, head, sizeof(head));
    out_bytes(o, data, n);
    return o->len;
}

static uint32_t frame_reject(out_t *o, uint8_t cmd, const char *reason)
{
    s_refused++;
    s_last_refusal = reason;
    const uint8_t ff = 0xFF;
    return frame_reply(o, cmd, &ff, 1u);
}

static uint32_t frame_u8(out_t *o, uint8_t cmd, uint32_t v)
{
    const uint8_t b = (uint8_t)v;
    s_accepted++;
    return frame_reply(o, cmd, &b, 1u);
}

static uint32_t frame_u32(out_t *o, uint8_t cmd, uint32_t v)
{
    uint8_t b[4];
    wr32(b, v);
    s_accepted++;
    return frame_reply(o, cmd, b, 4u);
}

static uint32_t frame_done(out_t *o, uint8_t cmd, const char *refusal)
{
    if (refusal != NULL) {
        return frame_reject(o, cmd, refusal);
    }
    s_accepted++;
    return o->len;
}

static uint16_t lock_bits(void)
{
    // LOCK targets 0..4 are the buttons; the axis targets are never set.
    return (uint16_t)(s_physical & 0x1Fu);
}

uint32_t kmcmd_frame(uint8_t cmd, const uint8_t *p, uint32_t len, uint8_t *out, uint32_t out_size)
{
    out_t o = {out, out_size, 0u};
    s_frames++;
    s_last_cmd_ms = now_ms();
    if (len > KMCMD_FRAME_PAYLOAD_MAX) {
        return frame_reject(&o, cmd, "toolong");
    }

    switch (cmd) {
    case KMCMD_OP_DEVICE: {
        if (len != 0u) {
            break;
        }
        const kmcmd_device_class_t cls = device_class();
        return frame_u8(&o, cmd, cls == KMCMD_DEVICE_MOUSE ? 0x01u : 0x00u);
    }
    case KMCMD_OP_FIRMWARE_VERSION:
        if (len != 0u) {
            break;
        }
        return frame_u32(&o, cmd, KMCMD_FIRMWARE_VERSION);
    case KMCMD_OP_BUTTONS:
        if (len == 0u) {
            return frame_u8(&o, cmd, s_bin_stream ? 1u : 0u);
        }
        if (len == 1u && p[0] <= 1u) {
            set_bin_stream(p[0] == 1u);
            return frame_done(&o, cmd, NULL);
        }
        break;
    case KMCMD_OP_MOVE_MASK:
    case KMCMD_OP_WHEEL_MASK:
        return frame_reject(&o, cmd, "noaxismask");
    case KMCMD_OP_MOVE:
    case KMCMD_OP_MOVE_NOW:
        if (len != 4u) {
            break;
        }
        return frame_done(&o, cmd, op_move((int16_t)rd16(p), (int16_t)rd16(p + 2), 0));
    case KMCMD_OP_WHEEL:
        if (len != 2u) {
            break;
        }
        return frame_done(&o, cmd, op_wheel((int16_t)rd16(p), false));
    case KMCMD_OP_INTERPOLATE:
        // No injection interpolation here: every move is sent as fast as the
        // one-deep queue takes it, which is a fixed spread of 0.
        if (len == 0u) {
            return frame_u8(&o, cmd, 0u);
        }
        if (len == 1u && p[0] == 0u) {
            return frame_u8(&o, cmd, 0u);
        }
        return frame_reject(&o, cmd, "nointerpolate");
    case KMCMD_OP_INPUT_STREAM:
        if (len == 1u && p[0] == 1u) {
            return frame_u8(&o, cmd, s_bin_stream ? 1u : 0u);
        }
        if (len == 2u && p[0] == 1u && p[1] <= 1u) {
            set_bin_stream(p[1] == 1u);
            return frame_done(&o, cmd, NULL);
        }
        return frame_reject(&o, cmd, "nostream");
    case KMCMD_OP_PHYS_BUTTONS:
        if (len != 0u) {
            break;
        }
        observe();
        return frame_u8(&o, cmd, physical_now());
    case KMCMD_OP_INJECT_SNAPSHOT: {
        if (len != 0u) {
            break;
        }
        uint8_t snap[KMCMD_SNAPSHOT_SIZE];
        memset(snap, 0, sizeof(snap));
        snap[0] = (uint8_t)(injected_now() & 0x1Fu);
        wr16(&snap[1], lock_bits());
        // [3] keyboard modifiers, [4..35] key bitmap: no keyboard injection.
        // [36] spread: 0, see INTERPOLATE.
        s_accepted++;
        return frame_reply(&o, cmd, snap, sizeof(snap));
    }
    case KMCMD_OP_LOCK:
        if (len == 1u && p[0] <= 13u) {
            return frame_u8(&o, cmd, (lock_bits() >> p[0]) & 1u);
        }
        if (len == 2u && p[0] <= 13u) {
            if (p[0] <= 4u) {
                return frame_done(&o, cmd, op_lock_button(1u << p[0], p[1]));
            }
            return frame_done(&o, cmd, op_lock_axis(p[1]));
        }
        break;
    case KMCMD_OP_CLICK:
        if (len == 1u || len == 2u || len == 4u) {
            const int32_t count = len >= 2u ? p[1] : 1;
            const int32_t hold = len == 4u ? (int32_t)rd16(p + 2) : 0;
            return frame_done(&o, cmd, op_click(p[0], count, hold, true));
        }
        break;
    case KMCMD_OP_MOVETO:
        if (len != 4u) {
            break;
        }
        return frame_done(&o, cmd, op_moveto(rd16(p), rd16(p + 2)));
    case KMCMD_OP_GETPOS: {
        if (len != 0u) {
            break;
        }
        observe();
        uint8_t b[4];
        wr16(b, (uint32_t)s_pos_x);
        wr16(b + 2, (uint32_t)s_pos_y);
        s_accepted++;
        return frame_reply(&o, cmd, b, 4u);
    }
    case KMCMD_OP_SCREEN:
        if (len == 0u) {
            uint8_t b[4];
            wr16(b, s_screen_w);
            wr16(b + 2, s_screen_h);
            s_accepted++;
            return frame_reply(&o, cmd, b, 4u);
        }
        if (len == 4u) {
            return frame_done(&o, cmd, op_screen(rd16(p), rd16(p + 2)));
        }
        break;
    case KMCMD_OP_SILENT:
        if (len != 4u) {
            break;
        }
        return frame_done(&o, cmd, op_silent(rd16(p), rd16(p + 2)));
    case KMCMD_OP_MOVING:
        if (len != 0u) {
            break;
        }
        return frame_u8(&o, cmd,
                        (s_pend_x != 0 || s_pend_y != 0 || s_silent_phase != SILENT_IDLE) ? 1u : 0u);
    case KMCMD_OP_AUTORELEASE:
        if (len == 0u) {
            return frame_u32(&o, cmd, s_autorelease_ms);
        }
        if (len == 4u) {
            const uint32_t ms = rd32(p);
            return frame_done(&o, cmd,
                              ms > KMCMD_AUTORELEASE_MAX_MS ? "badargs" : op_autorelease((int32_t)ms));
        }
        break;
    case KMCMD_OP_HEARTBEAT:
        if (len != 0u) {
            break;
        }
        return frame_done(&o, cmd, NULL);
    case KMCMD_OP_API_VERSION:
        if (len != 0u) {
            break;
        }
        return frame_u32(&o, cmd, KMCMD_API_VERSION);
    case KMCMD_OP_GET_BAUD:
        return frame_u32(&o, cmd, kmcmd_baud());
    case KMCMD_OP_SET_BAUD:
        if (len < 4u) {
            break;
        }
        return frame_done(&o, cmd, op_baud(rd32(p)));
    default:
        if (cmd >= KMCMD_OP_LEFT && cmd <= KMCMD_OP_SIDE2) {
            const uint32_t bit = 1u << (uint32_t)(cmd - KMCMD_OP_LEFT);
            if (len == 0u) {
                // The binary GET is the injected shadow only (0/1).
                return frame_u8(&o, cmd, (injected_now() & bit) != 0u ? 1u : 0u);
            }
            if (len == 1u) {
                return frame_done(&o, cmd, op_button(bit, p[0]));
            }
            break;
        }
        if (cmd >= KMCMD_OP_LEFT_MASK && cmd <= KMCMD_OP_SIDE2_MASK) {
            if (len == 1u) {
                return frame_done(&o, cmd,
                                  op_lock_button(1u << (uint32_t)(cmd - KMCMD_OP_LEFT_MASK), p[0]));
            }
            break;
        }
        // Keyboard (0x20..0x2B), controller (0x40/0x41/0x51/0x54, 0x71..0x75),
        // CONNECT (0x09, payload undocumented), FLICK (0x68, absent in V4.122),
        // raw XY (0x69/0x6A/0x6C) and undocumented management opcodes.
        return frame_reject(&o, cmd, "unsupported");
    }
    return frame_reject(&o, cmd, "badlength");
}

uint32_t kmcmd_take_events(uint8_t *out, uint32_t out_size)
{
    const uint32_t n = s_events_len < out_size ? s_events_len : out_size;
    memcpy(out, s_events, n);
    memmove(s_events, &s_events[n], s_events_len - n);
    s_events_len -= n;
    return n;
}

// --- the step ---------------------------------------------------------------------

bool kmcmd_step(void)
{
    observe();
    stream_events();

    // km.autorelease: no command for the period releases injected buttons.
    if (s_autorelease_ms != 0u && s_ops.millis != NULL && s_buttons != 0u &&
        due(s_last_cmd_ms + s_autorelease_ms)) {
        s_buttons = 0u;
        s_click_remaining = 0u;
    }

    // km.silent: once the outbound move has drained, click; once the click has
    // been released, move back by the same distance.
    if (s_silent_phase == SILENT_MOVING && s_pend_x == 0 && s_pend_y == 0) {
        s_click_bit = KMCMD_BUTTON_LEFT;
        s_click_remaining = 1u;
        s_click_hold = 0u;
        if (!click_hold_running()) {
            s_click_next_ms = now_ms();
        }
        s_silent_phase = SILENT_CLICKING;
    }
    if (s_silent_phase == SILENT_CLICKING && s_click_remaining == 0u && !click_hold_running()) {
        s_pend_x = sat_add32(s_pend_x, -s_silent_dx);
        s_pend_y = sat_add32(s_pend_y, -s_silent_dy);
        s_silent_phase = SILENT_IDLE;
    }

    if (s_physical != s_physical_sent) {
        if (s_ops.physical_mask == NULL || !s_ops.physical_mask(s_ops.ctx, s_physical)) {
            s_dropped++;
            return false;
        }
        s_physical_sent = s_physical;
        return true;
    }

    // Clicks before motion: a click queued behind a long move would land long
    // after the host asked for it.
    if (s_click_remaining != 0u && !click_hold_running() && due(s_click_next_ms)) {
        if (s_ops.buttons == NULL) {
            return false;
        }
        const uint32_t hold = s_click_hold != 0u ? s_click_hold : random_hold();
        // The engine restores what it held before the press, so pending plain
        // changes go out with the press.
        if (!s_ops.buttons(s_ops.ctx, s_buttons | s_click_bit, hold)) {
            s_dropped++;
            return false;
        }
        s_buttons_sent = s_buttons;
        s_click_remaining--;
        s_click_active = s_click_bit;
        s_click_hold_end = now_ms() + hold;
        s_click_next_ms = now_ms() + 2u * hold;  // hold, then a gap of the same length
        return true;
    }

    // A plain change waits for a running click's hold, which would otherwise be
    // cut short (and its restore would undo the change).
    if (s_buttons != s_buttons_sent && !click_hold_running()) {
        if (s_ops.buttons == NULL || !s_ops.buttons(s_ops.ctx, s_buttons, 0u)) {
            s_dropped++;
            return false;
        }
        s_buttons_sent = s_buttons;
        return true;
    }

    if (s_pend_x == 0 && s_pend_y == 0 && s_pend_wheel == 0 && s_pend_pan == 0) {
        return false;
    }
    if (s_ops.relative == NULL) {
        return false;
    }
    const int32_t cap = s_step_cap < 1 ? KMCMD_STEP_MAX : s_step_cap;
    const int32_t saved[4] = {s_pend_x, s_pend_y, s_pend_wheel, s_pend_pan};
    const int16_t dx = take(&s_pend_x, cap);
    const int16_t dy = take(&s_pend_y, cap);
    // One wheel/pan notch per step: Windows rejects multi-step scrolls, so the
    // clamp is on the step and the total still happens.
    const int16_t wheel = take(&s_pend_wheel, 1);
    const int16_t pan = take(&s_pend_pan, 1);
    if (!s_ops.relative(s_ops.ctx, dx, dy, wheel, pan)) {
        s_pend_x = saved[0];
        s_pend_y = saved[1];
        s_pend_wheel = saved[2];
        s_pend_pan = saved[3];
        s_dropped++;
        return false;
    }
    if (!s_obs_valid) {
        // No telemetry: the estimate can only follow what we sent.
        s_pos_x += dx;
        s_pos_y += dy;
        clamp_pos();
    }
    return true;
}

bool kmcmd_pending(void)
{
    return s_pend_x != 0 || s_pend_y != 0 || s_pend_wheel != 0 || s_pend_pan != 0 ||
           s_click_remaining != 0u || s_buttons != s_buttons_sent ||
           s_physical != s_physical_sent || s_silent_phase != SILENT_IDLE;
}

uint32_t kmcmd_pending_counts(void)
{
    const int32_t axes[4] = {s_pend_x, s_pend_y, s_pend_wheel, s_pend_pan};
    uint32_t total = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        total += (uint32_t)abs32(axes[i]);
    }
    return total;
}

void kmcmd_set_link(bool up)
{
    if (up) {
        return;
    }
    // The FPGA drops its session with the link: every queued count and every
    // mask is void, and replaying them would be a stale move or a stuck button.
    s_pend_x = 0;
    s_pend_y = 0;
    s_pend_wheel = 0;
    s_pend_pan = 0;
    s_click_remaining = 0u;
    s_click_active = 0u;
    s_silent_phase = SILENT_IDLE;
    s_buttons = 0u;
    s_buttons_sent = 0u;
    s_physical = 0u;
    s_physical_sent = 0u;
    s_abs_mask = 0u;
    s_abs_hold_pending = false;
    memset(s_abs_values, 0, sizeof(s_abs_values));
}

void kmcmd_set_mode(kmcmd_mode_t mode)
{
    s_mode = mode;
}

kmcmd_mode_t kmcmd_mode(void)
{
    return s_mode;
}

uint32_t kmcmd_baud(void)
{
    return s_baud != 0u ? s_baud : KMCMD_BAUD_DEFAULT;
}

bool kmcmd_echo(void)
{
    return s_echo;
}

void kmcmd_init(const kmcmd_ops_t *ops)
{
    s_ops = *ops;
    s_mode = KMCMD_MODE_MAKCU;
    s_echo = false;
    s_baud = KMCMD_BAUD_DEFAULT;
    s_buttons = 0u;
    s_buttons_sent = 0u;
    s_physical = 0u;
    s_physical_sent = 0u;
    s_abs_mask = 0u;
    s_abs_hold_pending = false;
    memset(s_abs_values, 0, sizeof(s_abs_values));
    s_pend_x = 0;
    s_pend_y = 0;
    s_pend_wheel = 0;
    s_pend_pan = 0;
    s_step_cap = KMCMD_STEP_MAX;
    s_click_bit = 0u;
    s_click_remaining = 0u;
    s_click_hold = 0u;
    s_click_next_ms = 0u;
    s_click_hold_end = 0u;
    s_click_active = 0u;
    s_rand = 0x2545F491u;
    s_silent_phase = SILENT_IDLE;
    s_screen_w = KMCMD_SCREEN_DEFAULT_W;
    s_screen_h = KMCMD_SCREEN_DEFAULT_H;
    s_pos_x = (int32_t)KMCMD_SCREEN_DEFAULT_W / 2;
    s_pos_y = (int32_t)KMCMD_SCREEN_DEFAULT_H / 2;
    s_obs_valid = false;
    s_obs_buttons = 0u;
    s_text_stream = 0u;
    s_bin_stream = false;
    s_stream_text_last = 0u;
    s_stream_bin_last = 0u;
    s_events_len = 0u;
    s_events_overflow = false;
    s_autorelease_ms = 0u;
    s_last_cmd_ms = now_ms();
    s_accepted = 0u;
    s_refused = 0u;
    s_dropped = 0u;
    s_frames = 0u;
    s_last_refusal = "";
}

uint32_t kmcmd_accepted(void)
{
    return s_accepted;
}

uint32_t kmcmd_refused(void)
{
    return s_refused;
}

uint32_t kmcmd_dropped(void)
{
    return s_dropped;
}

uint32_t kmcmd_frames(void)
{
    return s_frames;
}

const char *kmcmd_last_refusal(void)
{
    return s_last_refusal;
}
