// kmcmd: the MAKCU V4 command set (text KM_API and binary MAK_API), served on
// the client-facing CDC port.
//
// The contract is third-party: MAKCU host software is the caller and cannot be
// changed to suit us. The reference is the official MAKCU V4 documentation
// (makcu.com/api, makcu.com/api/versions), emulating the V4.122 official
// build. Where this module departs from what a MAKCU does, it is because the
// hardware cannot do it, and the reply is then exactly what the spec says a
// device without the capability answers: `ERR` on the text port, and the
// rejection frame DE AD 01 00 <cmd> FF on the binary one.
//
// --- Text framing (KM_API) ----------------------------------------------------
//
// A line is `[km.|.]name(args)`, terminated by CR or LF. The V4.039+ tolerant
// parser is followed: leading/trailing blanks are ignored, anything after the
// closing ')' is ignored (`km.left(1))#12`), a missing ')' is taken as closed,
// and a decimal argument is truncated. A blank line, or a lone ')', gets no
// reply at all.
//
//   query:     "<result>\r\n>>> "
//   mutation:  nothing while echo is off (the V4.036+ default)
//   error:     "ERR\r\n>>> "  -- unknown or unsupported command, bad argument,
//              or nothing to inject into
//
// With km.echo(1) every reply is preceded by the received line and CRLF, so a
// mutation answers "<line>\r\n>>> ". km.version() is never echoed (V4.039+)
// and always answers "km.MAKCU\r\n>>> ".
//
// --- Binary framing (MAK_API) ---------------------------------------------------
//
// DE AD | LEN:u16 LE | CMD:u8 | PAYLOAD[LEN]. A GET answers in the same frame
// shape; an accepted SET answers nothing; a rejected GET or SET answers
// DE AD 01 00 CMD FF. The byte-stream framing (telling a frame from a text
// line) is console.c's job; kmcmd_frame_payload_length() tells it how many
// payload bytes a frame really carries, which differs from LEN for the legacy
// 0xA4/0xA5 baud frames (the py-lib's DE AD 05 00 A5 <u32> counts CMD in LEN).
//
// --- What this device can and cannot express ----------------------------------
//
// The FPGA offers RELATIVE (additive: candidate = real_delta + injected),
// BUTTON_STATE (an injected button mask, with an optional hold after which it
// restores the previous mask), PHYSICAL_MASK (which of the real device's BUTTONS
// are suppressed -- there is no motion or wheel mask) and ABSOLUTE (pad
// channels). It also streams every report it forwards to the PC back to the MCU
// as best-effort telemetry, AFTER injection and masking. That telemetry is the
// `observe` op below, and it is the only view of the physical mouse there is:
//
//   - a physical button is visible only while it is neither injected nor
//     masked (the PC sees the OR of the two, and a masked button not at all);
//   - the pointer estimate (getpos/moveto/silent) integrates the X/Y the PC
//     accepted, like a MAKCU's, but the telemetry queue may drop a report under
//     load, so the estimate can drift by what was in the dropped reports.
//
// Keyboard injection, controller injection/streaming, axis masks
// (move_mask/wheel_mask/lock_mx...), raw XY receipts and interpolation are not
// in the hardware, and answer as unsupported.
//
// --- Why a move is a budget and not a delta ----------------------------------
//
// km.move(300,450) is a one-shot displacement, but the injected X/Y field is the
// mouse's own and the engine rejects a field whose sum leaves its range -- on
// an 8-bit mouse one RELATIVE carrying 300 does not clip, it vanishes. A move is
// therefore held as a budget and drained by kmcmd_step() in steps of at most
// KMCMD_STEP_MAX, one RELATIVE per call, summing exactly to the request.
//
// The `pad.` namespace (pad.lx(v)..pad.rt(v), pad.hat(d), pad.btn(n,s),
// pad.release(), pad.hold(ms)) is this device's own extension for game pads. No
// MAKCU command starts with `pad.`, so it cannot capture a MAKCU line; on a
// real MAKCU the same line would be ERR.

#ifndef HURRA_MCXN947_KMCMD_H
#define HURRA_MCXN947_KMCMD_H

#include <stdbool.h>
#include <stdint.h>

// Largest per-axis magnitude in one emitted RELATIVE. The injected value is
// added to the physical report's own; 64 leaves 63 counts of headroom on an
// 8-bit field before concurrent physical motion makes the sum overflow.
#define KMCMD_STEP_MAX 64

// Longest text line accepted (without its terminator). The longest MAKCU line
// worth parsing is a move with Bezier arguments; km.string is unsupported.
#define KMCMD_LINE_MAX 128u

// Longest reply: an echoed line, a result and the prompt; or a 40-byte binary
// snapshot frame.
#define KMCMD_REPLY_MAX (KMCMD_LINE_MAX + 64u)

// Largest binary payload kept. Longer declared payloads are consumed by the
// framer and rejected.
#define KMCMD_FRAME_PAYLOAD_MAX 256u

// Largest unsolicited output (stream events) buffered between kmcmd_step() and
// kmcmd_take_events().
#define KMCMD_EVENTS_MAX 128u

#define KMCMD_SEGMENTS_MAX 512u

// km.api_version() / 0x70. V4.105..V4.130 report 1, V4.131+ report 2; the
// emulated build is V4.122.
#define KMCMD_API_VERSION 1u
// 0x04 FIRMWARE_VERSION: this firmware's own build number, not a MAKCU one.
#define KMCMD_FIRMWARE_VERSION 1u

#define KMCMD_BAUD_DEFAULT 115200u
#define KMCMD_BAUD_FAST 4000000u
#define KMCMD_AUTORELEASE_MAX_MS 60000u
#define KMCMD_CLICK_COUNT_MAX 255u
#define KMCMD_CLICK_HOLD_MAX_MS 5000u
#define KMCMD_CLICK_RANDOM_MIN_MS 35u
#define KMCMD_CLICK_RANDOM_MAX_MS 75u
#define KMCMD_SCREEN_MAX 32767u
#define KMCMD_SCREEN_DEFAULT_W 1920u
#define KMCMD_SCREEN_DEFAULT_H 1080u
#define KMCMD_MOVETO_MAX 32766u
#define KMCMD_SNAPSHOT_SIZE 40u

// MAK_API opcodes this module knows by name.
enum {
    KMCMD_OP_DEVICE = 0x02,
    KMCMD_OP_FIRMWARE_VERSION = 0x04,
    KMCMD_OP_BUTTONS = 0x10,
    KMCMD_OP_LEFT = 0x11,
    KMCMD_OP_SIDE2 = 0x15,
    KMCMD_OP_MOVE_MASK = 0x16,
    KMCMD_OP_WHEEL_MASK = 0x17,
    KMCMD_OP_MOVE = 0x18,
    KMCMD_OP_WHEEL = 0x19,
    KMCMD_OP_LEFT_MASK = 0x1A,
    KMCMD_OP_SIDE2_MASK = 0x1E,
    KMCMD_OP_INTERPOLATE = 0x1F,
    KMCMD_OP_INPUT_STREAM = 0x52,
    KMCMD_OP_INPUT_CHANGE = 0x53,
    KMCMD_OP_PHYS_BUTTONS = 0x55,
    KMCMD_OP_INJECT_SNAPSHOT = 0x56,
    KMCMD_OP_LOCK = 0x60,
    KMCMD_OP_CLICK = 0x61,
    KMCMD_OP_MOVETO = 0x62,
    KMCMD_OP_GETPOS = 0x63,
    KMCMD_OP_SCREEN = 0x64,
    KMCMD_OP_SILENT = 0x65,
    KMCMD_OP_MOVING = 0x66,
    KMCMD_OP_MOVE_NOW = 0x67,
    KMCMD_OP_AUTORELEASE = 0x6E,
    KMCMD_OP_HEARTBEAT = 0x6F,
    KMCMD_OP_API_VERSION = 0x70,
    KMCMD_OP_GET_BAUD = 0xA4,
    KMCMD_OP_SET_BAUD = 0xA5,
};

typedef enum {
    KMCMD_BUTTON_LEFT = 1u << 0,
    KMCMD_BUTTON_RIGHT = 1u << 1,
    KMCMD_BUTTON_MIDDLE = 1u << 2,
    KMCMD_BUTTON_SIDE1 = 1u << 3,
    KMCMD_BUTTON_SIDE2 = 1u << 4,
} kmcmd_button_t;

typedef enum {
    KMCMD_DEVICE_UNKNOWN = 0,  // no verdict yet: wait
    KMCMD_DEVICE_NONE,         // judged: nothing injectable (a keyboard)
    KMCMD_DEVICE_MOUSE,
    KMCMD_DEVICE_PAD,
} kmcmd_device_class_t;

// Pad channels, numbered as injection_wire.h's ABSOLUTE channels (kmcmd must
// not include that header -- the host tests build without it).
typedef enum {
    KMCMD_PAD_LX = 0,
    KMCMD_PAD_LY = 1,
    KMCMD_PAD_RX = 2,
    KMCMD_PAD_RY = 3,
    KMCMD_PAD_LT = 4,
    KMCMD_PAD_RT = 5,
    KMCMD_PAD_HAT = 6,
} kmcmd_pad_channel_t;
#define KMCMD_PAD_CHANNELS 7u
#define KMCMD_PAD_HAT_NULL 8

// What the client port speaks. MAKCU is zero so that zero-initialised BSS --
// the state before kmcmd_init() -- is already the client-facing default.
typedef enum {
    KMCMD_MODE_MAKCU = 0,  // MAKCU V4 framing (prompt, echo, ERR)
    KMCMD_MODE_KMBOX,      // same commands, no prompt and no echo
    KMCMD_MODE_OFF,        // client port ignored (bench use)
} kmcmd_mode_t;

// What the FPGA's report telemetry says the PC is being sent.
typedef struct {
    uint32_t buttons;  // bit n = button n+1, as forwarded (physical | injected, after masks)
    int32_t sum_x;     // running totals of the forwarded X/Y; wrap freely,
    int32_t sum_y;     //   only differences are used
} kmcmd_observation_t;

typedef struct {
    // Queue one one-shot RELATIVE. Each argument is already bounded to
    // +/-KMCMD_STEP_MAX (wheel and pan to +/-1). False means "not now"; the
    // budget is kept and retried on a later kmcmd_step().
    bool (*relative)(void *ctx, int16_t dx, int16_t dy, int16_t wheel, int16_t pan);
    // Set the injected button mask (BUTTON_STATE). `hold_ms` is 0 for a plain
    // state change; non-zero presses for that long and then restores the mask
    // that was held before.
    bool (*buttons)(void *ctx, uint32_t mask, uint32_t hold_ms);
    // Set the PHYSICAL_MASK button mask -- which of the real device's buttons
    // are suppressed on the way to the PC.
    bool (*physical_mask)(void *ctx, uint32_t mask);
    // Replace the held pad vector (ABSOLUTE): bit k of `mask` holds channel k at
    // normalized[k]. Values are -32768..32767 for the axes and the raw 0..7 /
    // KMCMD_PAD_HAT_NULL for the hat; the sink scales to the field's range.
    // `expect_hold`: refuse if the pad.hold timer is no longer running.
    bool (*absolute)(void *ctx, uint8_t mask, const int16_t normalized[KMCMD_PAD_CHANNELS],
                     bool expect_hold);
    // Arm the sink's release timer: after `ms` it sends mask 0 by itself.
    bool (*absolute_hold)(void *ctx, uint32_t ms);
    // True while that timer is armed or its release is still waiting to go out.
    bool (*absolute_hold_active)(void *ctx);
    // True once the FPGA would honour a command. NULL is NOT ready.
    bool (*ready)(void *ctx);
    // What is attached. NULL means only `ready` gates.
    kmcmd_device_class_t (*device_class)(void *ctx);
    // The latest report telemetry. False (or NULL) means none is available:
    // physical buttons then read as released and the pointer estimate falls
    // back to counting this module's own emitted motion.
    bool (*observe)(void *ctx, kmcmd_observation_t *out);
    // A free-running millisecond clock. NULL: every timer is due at once
    // (clicks lose their gap and hold timing, autorelease never fires).
    uint32_t (*millis)(void *ctx);
    void *ctx;
} kmcmd_ops_t;

void kmcmd_init(const kmcmd_ops_t *ops);

void kmcmd_set_mode(kmcmd_mode_t mode);
kmcmd_mode_t kmcmd_mode(void);

// One text line, without its terminator. Writes the complete reply (possibly
// nothing) into `out` and returns its length; the reply is not NUL-terminated.
// In KMCMD_MODE_OFF nothing is parsed and 0 is returned.
uint32_t kmcmd_line(const char *line, uint8_t *out, uint32_t out_size);

// How many payload bytes follow CMD for a frame whose header declared `declared`.
// Equal to `declared` except for the legacy baud frames.
uint32_t kmcmd_frame_payload_length(uint8_t cmd, uint16_t declared);

// One complete binary frame. `length` is the payload length the framer
// consumed; when it exceeds KMCMD_FRAME_PAYLOAD_MAX only the first
// KMCMD_FRAME_PAYLOAD_MAX bytes are in `payload` and the frame is rejected.
// Returns the reply length (0 for an accepted SET).
uint32_t kmcmd_frame(uint8_t cmd, const uint8_t *payload, uint32_t length, uint8_t *out,
                     uint32_t out_size);

// Unsolicited output (km.buttons / input-stream events) produced by
// kmcmd_step(). Copies and removes up to `out_size` bytes.
uint32_t kmcmd_take_events(uint8_t *out, uint32_t out_size);

// Link state edge. Going down discards every queued count and every mask, as
// the FPGA drops its session with the link.
void kmcmd_set_link(bool up);

// Emit at most one sink call. Call from the foreground loop. Returns true if
// something was sent.
bool kmcmd_step(void);
bool kmcmd_pending(void);
uint32_t kmcmd_pending_counts(void);

// The baud rate a host last set (km.baud / 0xA5). The CDC port ignores it --
// the rate is virtual on USB -- but a client reads it back.
uint32_t kmcmd_baud(void);
bool kmcmd_echo(void);

// Diagnostics for the debug console.
uint32_t kmcmd_accepted(void);
uint32_t kmcmd_refused(void);
uint32_t kmcmd_dropped(void);
uint32_t kmcmd_frames(void);
// Why the last ERR was sent (a short token), or "" if none yet.
const char *kmcmd_last_refusal(void);

#endif  // HURRA_MCXN947_KMCMD_H
