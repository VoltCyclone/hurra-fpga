// The CDC console: line editing and command dispatch. Portable; see console.h.

#include <stddef.h>

#include "console.h"
#include "fault.h"
#include "kmcmd.h"
#include "reset_cause.h"

_Static_assert(FAULT_CAUSE_TEXT_MAX >= RESET_CAUSE_TEXT_MAX,
               "stats detail buffer must fit reset-cause text");

static console_ops_t s_ops;

static char s_line[CONSOLE_LINE_MAX + 1u];
static uint32_t s_length;
static bool s_overflowed;

static uint32_t s_client_dropped;

static bool s_flood;
static uint32_t s_flood_bytes;
static uint32_t s_dropped;

// --- Output ----------------------------------------------------------------

static uint32_t console_strlen(const char *s)
{
    uint32_t n = 0u;
    while (s[n] != '\0') {
        n++;
    }
    return n;
}

// Every byte leaves through here, so the drop accounting has exactly one
// place to be wrong. A short write is normal (see console.h) and is counted,
// not retried: retrying is the blocking behaviour the split exists to avoid.
static void console_emit(const char *data, uint32_t length)
{
    if (s_ops.write == NULL || length == 0u) {
        return;
    }
    const uint32_t taken = s_ops.write(s_ops.ctx, data, length);
    if (taken < length) {
        s_dropped += length - taken;
    }
}

static void console_put(const char *s)
{
    console_emit(s, console_strlen(s));
}

uint32_t console_format_u32(uint32_t value, char *out)
{
    char reversed[10];
    uint32_t n = 0u;

    if (value == 0u) {
        out[0] = '0';
        out[1] = '\0';
        return 1u;
    }
    while (value != 0u && n < sizeof(reversed)) {
        reversed[n++] = (char)('0' + (value % 10u));
        value /= 10u;
    }

    const uint32_t digits = n;
    for (uint32_t i = 0u; i < digits; ++i) {
        out[i] = reversed[digits - 1u - i];
    }
    out[digits] = '\0';
    return digits;
}

// `name=value ` -- the shape the step-3 debug UART report already used, kept
// so that a reader moving from the UART to this console does not have to
// learn a second layout, and so the two can be diffed during the changeover.
static void console_field(const char *name, uint32_t value)
{
    char digits[11];
    console_put(name);
    console_put("=");
    const uint32_t n = console_format_u32(value, digits);
    console_emit(digits, n);
    console_put(" ");
}

// --- Commands --------------------------------------------------------------

static void console_prompt(void)
{
    console_put("hurra> ");
}

static bool console_equal(const char *a, const char *b)
{
    uint32_t i = 0u;
    while (a[i] != '\0' && b[i] != '\0') {
        if (a[i] != b[i]) {
            return false;
        }
        i++;
    }
    return a[i] == b[i];
}

// `name` matched, and the rest of the line is either empty or begins with a
// space. Returns the first argument character (possibly the terminator) or NULL
// when `name` is not the command on this line. `kmmode` and `fault` use this;
// every other command is an exact match.
static const char *console_argument(const char *line, const char *name)
{
    uint32_t i = 0u;
    while (name[i] != '\0') {
        if (line[i] != name[i]) {
            return NULL;
        }
        i++;
    }
    if (line[i] != '\0' && line[i] != ' ') {
        return NULL;
    }
    while (line[i] == ' ') {
        i++;
    }
    return &line[i];
}

static void cmd_help(void)
{
    console_put("commands:\r\n"
                "  help       list these commands\r\n"
                "  stats      print link counters to compare with the FPGA's registers\r\n"
                "  version    print the firmware identity\r\n"
                "  flood      fill this console with output until any key is pressed\r\n"
                "  cpu1halt   hold CPU1 in reset; the link keeps running\r\n"
                "  cpu1start  release CPU1 again\r\n"
                "  kmmode     show or set the client port's protocol: makcu|kmbox|off\r\n"
                "  fault      trigger a CPU fault, usage|bus|hard|stack|fp (HALTS MCU)\r\n");
}

static const char *km_mode_name(kmcmd_mode_t mode)
{
    switch (mode) {
        case KMCMD_MODE_MAKCU:
            return "makcu";
        case KMCMD_MODE_KMBOX:
            return "kmbox";
        default:
            return "off";
    }
}

// `kmmode` with no argument reports; with one it sets. An unrecognised argument
// prints the usage and changes nothing -- leaving the mode alone while looking
// like a success is how a host ends up talking a protocol the device is not
// listening for.
static void cmd_kmmode(const char *argument)
{
    if (argument[0] == '\0') {
        console_put("kmmode ");
        console_put(km_mode_name(kmcmd_mode()));
        console_put("\r\n");
        return;
    }
    if (console_equal(argument, "off")) {
        kmcmd_set_mode(KMCMD_MODE_OFF);
    } else if (console_equal(argument, "makcu")) {
        kmcmd_set_mode(KMCMD_MODE_MAKCU);
    } else if (console_equal(argument, "kmbox")) {
        kmcmd_set_mode(KMCMD_MODE_KMBOX);
    } else {
        console_put("usage: kmmode off|makcu|kmbox\r\n");
        return;
    }
    console_put("kmmode ");
    console_put(km_mode_name(kmcmd_mode()));
    console_put("\r\n");
}

static void cmd_version(void)
{
    console_put("hurra-adapter mcxn947 step5 (cpu0: link + console; cpu1: idle)\r\n");
}

static void cmd_stats(void)
{
    console_stats_t s;

    // A zeroed struct is a truthful answer to "no provider bound" and a
    // wrong-looking one to a reader, which is the right way round: every
    // counter reading zero while the link is up is not a plausible sample.
    for (uint32_t i = 0u; i < sizeof(s); ++i) {
        ((uint8_t *)&s)[i] = 0u;
    }
    if (s_ops.stats != NULL) {
        s_ops.stats(s_ops.ctx, &s);
    }

    // Grouped the way the gate reads them: what the FPGA can also see first,
    // then what only this side knows.
    console_put("link ");
    console_put(s.link_ready ? "ready" : "DOWN");
    console_put("\r\n  ");
    console_field("slots", s.slots);
    console_field("idle", s.idle);
    console_field("deliverable", s.deliverable);
    console_put("\r\n  ");
    console_field("sof", s.bad_sof);
    console_field("crc", s.bad_crc);
    console_field("len", s.bad_length);
    console_field("typ", s.bad_type);
    console_put("\r\n  ");
    console_field("dup", s.duplicate);
    console_field("stale", s.stale);
    console_field("gap", s.sequence_gap);
    console_field("ringdrop", s.ring_drop);
    console_put("\r\n  ");
    console_field("isr", s.isr_entries);
    console_field("stall", s.retire_stalls);
    console_field("daddr", s.daddr_out_of_range);
    console_put("\r\n  ");
    console_field("recov", s.recoveries);
    console_field("framing", s.framing_recoveries);
    console_field("gapto", s.gap_wait_timeouts);
    console_put("\r\n  ");
    console_field("flood", s_flood_bytes);
    console_field("txdrop", s_dropped);
    console_field("dbgtxdrop", s.debug_tx_drop);
    console_field("up_ms", s.uptime_ms);
    console_put("\r\n  snapshot ");
    console_field("snapshot_seq", s.snapshot_seq);
    console_field("snapshot_slots", s.snapshot_slot_counter);
    console_field("snapshot_fail", s.snapshot_read_failures);
    char detail[FAULT_CAUSE_TEXT_MAX];
    (void)reset_cause_format(s.reset_srs, detail, sizeof(detail));
    console_put("\r\n  reset ");
    console_put(detail);
    console_put(" ");
    console_field("srs", s.reset_srs);
    console_put("\r\n  cpu1 ");
    if (s.cpu1_held_in_reset) {
        console_put("HELD-IN-RESET ");
    } else if (!s.cpu1_released) {
        console_put("NOT-RELEASED(no image) ");
    }
    console_put(s.cpu1_alive ? "alive " : "DOWN ");
    console_field("boot", s.cpu1_boot_count);
    console_field("heartbeat", s.cpu1_heartbeat);
    console_field("frames", s.cpu1_frames);
    console_field("blits", s.cpu1_blits);
    console_field("blitrej", s.cpu1_blit_rejects);
    console_put(" panel=");
    if ((s.cpu1_display_flags & 1u) == 0u) {
        console_put("ABSENT");
    } else if ((s.cpu1_display_flags & 2u) != 0u) {
        console_put("ok/FAULT");
    } else {
        console_put("ok");
    }
    console_put(" ");
    console_field("seen_slots", s.cpu1_seen_slot_counter);
    if ((s.cpu1_fault_flags & CONSOLE_CPU1_FAULT_VALID) != 0u) {
        const fault_kind_t kind = (fault_kind_t)(
            (s.cpu1_fault_flags & CONSOLE_CPU1_FAULT_KIND_MASK) >>
            CONSOLE_CPU1_FAULT_KIND_SHIFT);
        (void)fault_format_causes(s.cpu1_fault_cfsr, detail, sizeof(detail));
        console_put("\r\n  cpu1 FAULT ");
        console_put(fault_kind_name(kind));
        console_put(" ");
        console_put(detail);
        console_put(" ");
        console_field("pc", s.cpu1_fault_pc);
        console_field("lr", s.cpu1_fault_lr);
        console_field("cfsr", s.cpu1_fault_cfsr);
        console_field("hfsr", s.cpu1_fault_hfsr);
        if ((s.cpu1_fault_cfsr & FAULT_CFSR_MMARVALID) != 0u) {
            console_field("mmfar", s.cpu1_fault_mmfar);
        }
        if ((s.cpu1_fault_cfsr & FAULT_CFSR_BFARVALID) != 0u) {
            console_field("bfar", s.cpu1_fault_bfar);
        }
    }
    // Appended, not inserted: the eleven counters above are compared field for
    // field against the FPGA's own registers, and these three are neither
    // visible to nor meaningful for it. km_no counts commands this device
    // cannot express (see kmcmd.h) and km_drop counts sink refusals, which are
    // the one-deep command queue being busy rather than an error.
    console_put("\r\n  km ");
    console_put(km_mode_name(kmcmd_mode()));
    console_put(" ");
    console_field("km_ok", kmcmd_accepted());
    console_field("km_no", kmcmd_refused());
    console_field("km_drop", kmcmd_dropped());
    // Undrained counts still owed to the wire. A move is a budget, so accepted
    // commands and emitted ones are different numbers; without this the two
    // cannot be told apart from outside.
    console_field("km_budget", kmcmd_pending_counts());
    console_field("km_frames", kmcmd_frames());
    console_field("km_baud", kmcmd_baud());
    console_field("km_txdrop", s_client_dropped);
    // The client port only ever says ERR, as a MAKCU does; this is the why.
    console_put("km_last=");
    console_put(kmcmd_last_refusal()[0] != '\0' ? kmcmd_last_refusal() : "-");
    console_put("\r\n");
}

static void cmd_flood(void)
{
    s_flood = true;
    s_flood_bytes = 0u;
    console_put("flooding; send any byte to stop\r\n");
}

static void cmd_cpu1(bool start)
{
    void (*const action)(void *) =
        start ? (s_ops.cpu1_start) : (s_ops.cpu1_halt);
    if (action == NULL) {
        console_put("no CPU1 on this build\r\n");
        return;
    }
    action(s_ops.ctx);
    // Deliberately reports the request, not an outcome. Confirming that CPU1
    // actually stopped or started would mean waiting on CPU1, and the whole
    // point of this split is that CPU0 never does. Read `stats` to see what
    // the heartbeat did.
    console_put(start ? "cpu1 release requested\r\n" : "cpu1 held in reset\r\n");
}

static void fault_usage(void)
{
    console_put("usage: fault usage|bus|hard|stack|fp (HALTS MCU)\r\n");
}

static void cmd_fault(const char *argument)
{
    fault_injection_t injection;
    const char *intent;

    if (console_equal(argument, "usage")) {
        injection = FAULT_INJECTION_USAGE;
        intent = "UsageFault (UDF)";
    } else if (console_equal(argument, "bus")) {
        injection = FAULT_INJECTION_BUS;
        intent = "BusFault (reserved-address read)";
    } else if (console_equal(argument, "hard")) {
        injection = FAULT_INJECTION_HARD;
        intent = "HardFault (forced BusFault escalation)";
    } else if (console_equal(argument, "stack")) {
        injection = FAULT_INJECTION_STACK;
        intent = "stack overflow (MSPLIM)";
    } else if (console_equal(argument, "fp")) {
        injection = FAULT_INJECTION_FP;
        intent = "FP extended frame plus UsageFault";
    } else {
        fault_usage();
        return;
    }

    if (s_ops.fault_inject == NULL) {
        console_put("fault injection unavailable on this build\r\n");
        return;
    }

    console_put("WARNING: fault injection WILL HALT MCU; provoking ");
    console_put(intent);
    console_put("\r\n");
    if (!s_ops.fault_inject(s_ops.ctx, injection)) {
        console_put("fault injection did not trap or is unsupported on this core\r\n");
    }
}

static void console_dispatch(void)
{
    s_line[s_length] = '\0';

    // Argument-taking built-ins are resolved once here rather than inside the
    // exact-match chain below.
    const char *const km_argument = console_argument(s_line, "kmmode");
    const char *const fault_argument = console_argument(s_line, "fault");

    if (s_overflowed) {
        // Say so rather than acting on a truncated line: acting would run
        // whatever the first CONSOLE_LINE_MAX bytes happened to spell.
        console_put("line too long\r\n");
    } else if (s_length == 0u) {
        // Bare Enter: just re-prompt.
    } else if (console_equal(s_line, "help") || console_equal(s_line, "?")) {
        cmd_help();
    } else if (console_equal(s_line, "stats")) {
        cmd_stats();
    } else if (console_equal(s_line, "version")) {
        cmd_version();
    } else if (console_equal(s_line, "flood")) {
        cmd_flood();
    } else if (console_equal(s_line, "cpu1halt")) {
        cmd_cpu1(false);
    } else if (console_equal(s_line, "cpu1start")) {
        cmd_cpu1(true);
    } else if (fault_argument != NULL) {
        cmd_fault(fault_argument);
    } else if (km_argument != NULL) {
        cmd_kmmode(km_argument);
    } else {
        // km.* lines are not taken here: MAKCU clients talk to the client
        // port (console_client_*), which has its own framing. Keeping the two
        // apart is what lets this console keep its prompt and echo without
        // either leaking into a client's byte stream.
        console_put("unknown command; try help (km.* goes to the client port)\r\n");
    }

    s_length = 0u;
    s_overflowed = false;
    console_prompt();
}

// --- Input -----------------------------------------------------------------

void console_feed(const uint8_t *data, uint32_t length)
{
    for (uint32_t i = 0u; i < length; ++i) {
        const char c = (char)data[i];

        // Any input stops a flood, including the newline that a terminal
        // sends on its own. That is deliberate: the operator's escape hatch
        // must not itself require the pipe to be drainable.
        if (s_flood) {
            s_flood = false;
            console_put("\r\nflood stopped after ");
            char digits[11];
            const uint32_t n = console_format_u32(s_flood_bytes, digits);
            console_emit(digits, n);
            console_put(" bytes\r\n");
            console_prompt();
            continue;
        }

        if (c == '\r' || c == '\n') {
            console_put("\r\n");
            console_dispatch();
            continue;
        }
        if (c == '\b' || c == 0x7F) {
            if (s_length > 0u) {
                s_length--;
                console_put("\b \b");
            }
            continue;
        }
        // Printable ASCII only. Control bytes and anything above 0x7E are
        // dropped silently -- a terminal sending an arrow key must not be
        // able to put escape bytes into a command name.
        if (c < ' ' || c > '~') {
            continue;
        }
        if (s_length >= CONSOLE_LINE_MAX) {
            s_overflowed = true;
            continue;
        }
        s_line[s_length++] = c;
        console_emit(&c, 1u);
    }
}

void console_greet(void)
{
    console_put("\r\n");
    cmd_version();
    console_put("type help\r\n");
    console_prompt();
}

// --- Bulk load generator ---------------------------------------------------

bool console_flood_active(void)
{
    return s_flood;
}

uint32_t console_flood_bytes(void)
{
    return s_flood_bytes;
}

uint32_t console_dropped_bytes(void)
{
    return s_dropped;
}

void console_flood_step(void)
{
    if (!s_flood || s_ops.write == NULL) {
        return;
    }

    // 64 printable columns plus CRLF. Printable so the load can be watched in
    // a terminal, and line-terminated so a host reading it line-wise is not
    // itself the bottleneck.
    static const char chunk[] =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\r\n";
    const uint32_t chunk_len = (uint32_t)(sizeof(chunk) - 1u);

    // Bounded per call. The foreground loop also runs link_poll(), and an
    // unbounded fill would starve it for as long as the host kept reading --
    // which is precisely the failure mode this whole measurement is meant to
    // rule out, so the instrument must not cause it.
    for (uint32_t i = 0u; i < 16u; ++i) {
        const uint32_t taken = s_ops.write(s_ops.ctx, chunk, chunk_len);
        s_flood_bytes += taken;
        if (taken < chunk_len) {
            // Short write means the FIFO is full. Dropping the remainder is
            // correct here and is NOT counted against txdrop: the flood is a
            // load generator, not a message, so a partial chunk is the pipe
            // being saturated, which is the whole point.
            break;
        }
    }
}

// --- Lifecycle -------------------------------------------------------------

void console_init(const console_ops_t *ops)
{
    s_ops = *ops;
    s_length = 0u;
    s_overflowed = false;
    s_flood = false;
    s_flood_bytes = 0u;
    s_dropped = 0u;
}

// --- The client port --------------------------------------------------------
//
// The byte stream a MAKCU client sees. Nothing here is the debug console's: no
// prompt of its own, no per-character echo, no banner on open. Text lines and
// DE AD binary frames share the stream, so this is a small framer in front of
// kmcmd, which owns every reply byte.
//
// 0xDE never occurs in a text command, so it starts a frame wherever it
// appears, even mid-line; the partial line is kept and resumes after the
// frame. That is what makes the py-lib's 4 Mbaud switch frame
// (DE AD 05 00 A5 00 09 3D 00) safe: its payload, 0x3D '=' included, is
// consumed as payload and never reaches the next text line. A 0xDE not
// followed by 0xAD is dropped, and the byte after it is taken on its own.

typedef enum {
    CLIENT_TEXT = 0,
    CLIENT_SYNC,     // saw 0xDE
    CLIENT_LEN_LO,   // saw DE AD
    CLIENT_LEN_HI,
    CLIENT_CMD,
    CLIENT_PAYLOAD,
} client_state_t;

static console_client_ops_t s_client_ops;
static client_state_t s_client_state;
static char s_client_line[KMCMD_LINE_MAX + 1u];
static uint32_t s_client_length;
static bool s_client_overflowed;
static uint16_t s_frame_declared;
static uint8_t s_frame_cmd;
static uint32_t s_frame_expect;
static uint32_t s_frame_got;
static uint8_t s_frame_payload[KMCMD_FRAME_PAYLOAD_MAX];
static uint32_t s_frame_last_ms;
static uint32_t s_client_abandoned;

static void client_emit(const uint8_t *data, uint32_t length)
{
    if (s_client_ops.write == NULL || length == 0u) {
        return;
    }
    const uint32_t taken = s_client_ops.write(s_client_ops.ctx, data, length);
    if (taken < length) {
        s_client_dropped += length - taken;
    }
}

static void client_dispatch_frame(void)
{
    uint8_t reply[KMCMD_REPLY_MAX];
    const uint32_t n = kmcmd_frame(s_frame_cmd, s_frame_payload, s_frame_expect, reply,
                                   sizeof(reply));
    client_emit(reply, n);
    s_client_state = CLIENT_TEXT;
}

static void client_dispatch_line(void)
{
    uint8_t reply[KMCMD_REPLY_MAX];
    uint32_t n;
    s_client_line[s_client_length] = '\0';
    if (s_client_overflowed) {
        // Never act on a truncated line. kmcmd frames the refusal, so feed it
        // something that cannot parse.
        n = kmcmd_line("(", reply, sizeof(reply));
    } else {
        n = kmcmd_line(s_client_line, reply, sizeof(reply));
    }
    client_emit(reply, n);
    s_client_length = 0u;
    s_client_overflowed = false;
}

static void client_text_byte(uint8_t c)
{
    if (c == '\r' || c == '\n') {
        // CRLF gives an empty second line, which kmcmd answers with nothing.
        client_dispatch_line();
        return;
    }
    if (c < ' ' || c > '~') {
        return;  // not part of any command
    }
    if (s_client_length >= KMCMD_LINE_MAX) {
        s_client_overflowed = true;
        return;
    }
    s_client_line[s_client_length++] = (char)c;
}

// Frame states are every state but text. Leaving one without dispatching is
// the abandonment counted here.
static void client_abandon_frame(void)
{
    if (s_client_state != CLIENT_TEXT) {
        s_client_state = CLIENT_TEXT;
        s_client_abandoned++;
    }
}

// True once a frame has gone CONSOLE_CLIENT_FRAME_IDLE_MS without a byte. A
// header that declares more than the client sends, or a client that dies
// mid-frame, used to leave the framer in CLIENT_PAYLOAD for good: every later
// command, text or binary, was counted as payload of a frame that never ended.
static bool client_frame_stalled(uint32_t now)
{
    return s_client_state != CLIENT_TEXT && s_client_ops.millis != NULL &&
           now - s_frame_last_ms >= CONSOLE_CLIENT_FRAME_IDLE_MS;
}

void console_client_feed(const uint8_t *data, uint32_t length)
{
    if (kmcmd_mode() == KMCMD_MODE_OFF) {
        return;
    }
    if (length == 0u) {
        return;
    }
    // Checked before the bytes are taken, so a byte that arrives after the
    // timeout starts fresh even if no poll ran in the gap.
    const uint32_t now = s_client_ops.millis != NULL ? s_client_ops.millis(s_client_ops.ctx) : 0u;
    if (client_frame_stalled(now)) {
        client_abandon_frame();
    }
    s_frame_last_ms = now;
    for (uint32_t i = 0u; i < length; ++i) {
        const uint8_t c = data[i];
        switch (s_client_state) {
            case CLIENT_TEXT:
                if (c == 0xDEu) {
                    s_client_state = CLIENT_SYNC;
                } else {
                    client_text_byte(c);
                }
                break;
            case CLIENT_SYNC:
                if (c == 0xADu) {
                    s_client_state = CLIENT_LEN_LO;
                } else if (c != 0xDEu) {
                    s_client_state = CLIENT_TEXT;
                    client_text_byte(c);
                }
                break;
            case CLIENT_LEN_LO:
                s_frame_declared = c;
                s_client_state = CLIENT_LEN_HI;
                break;
            case CLIENT_LEN_HI:
                s_frame_declared = (uint16_t)(s_frame_declared | ((uint16_t)c << 8));
                s_client_state = CLIENT_CMD;
                break;
            case CLIENT_CMD:
                s_frame_cmd = c;
                s_frame_expect = kmcmd_frame_payload_length(c, s_frame_declared);
                s_frame_got = 0u;
                if (s_frame_expect == 0u) {
                    client_dispatch_frame();
                } else {
                    s_client_state = CLIENT_PAYLOAD;
                }
                break;
            case CLIENT_PAYLOAD:
                // An over-long payload is consumed in full and kept only up to
                // the buffer; kmcmd rejects it by its length.
                if (s_frame_got < KMCMD_FRAME_PAYLOAD_MAX) {
                    s_frame_payload[s_frame_got] = c;
                }
                s_frame_got++;
                if (s_frame_got == s_frame_expect) {
                    client_dispatch_frame();
                }
                break;
        }
    }
}

void console_client_poll(void)
{
    uint8_t events[KMCMD_EVENTS_MAX];
    const uint32_t n = kmcmd_take_events(events, sizeof(events));
    client_emit(events, n);
    if (s_client_ops.millis != NULL && client_frame_stalled(s_client_ops.millis(s_client_ops.ctx))) {
        client_abandon_frame();
    }
}

void console_client_reset(void)
{
    client_abandon_frame();
    s_client_length = 0u;
    s_client_overflowed = false;
}

uint32_t console_client_abandoned_frames(void)
{
    return s_client_abandoned;
}

uint32_t console_client_dropped_bytes(void)
{
    return s_client_dropped;
}

void console_client_init(const console_client_ops_t *ops)
{
    s_client_ops = *ops;
    s_client_dropped = 0u;
    console_client_reset();
    s_client_abandoned = 0u;
}
