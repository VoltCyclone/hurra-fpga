// Injection session: the MCU-side policy that turns a live, enumerated mouse
// into injected motion on the wire. It is the driver that sits above the
// transport (link.c / link_retire.c) and the frame builders (inj_command.c).
//
// The FPGA only acts on a RELATIVE command when a field map is committed and
// active and the command cites that map's generation (gateware.py command_fresh:
// link_ready & session_active & map_store.active_valid & rx_map_generation ==
// active_generation). So this session enforces the mandatory order:
//
//   WAIT_LINK -> WAIT_DESCRIPTOR -> WAIT_REPORT -> SEND_BEGIN/ENTRY/COMMIT
//             -> WAIT_COMMIT -> INJECTING
//
// The map is COMPILED from the device's own report descriptor, never assumed.
// Enumeration accepts any HID device, and a fixed boot-mouse map laid over a
// keyboard types keys, over a game pad moves a stick, and over a report-ID or
// 16-bit mouse lands in the wrong bytes. The foreground compiles each
// interface's descriptor (hid_mouse_layout.c) and offers the verdict here; only
// an interface inside a Generic Desktop / Mouse application ever gets a map. A
// device with none ends in NO_MOUSE, which kmcmd reports as `nomouse`.
//
// Addressing the descriptor cannot supply -- the endpoint, and the length the
// device actually sends -- is learned from the first matching REPORT_FRAGMENT.
// Everything here is portable and MMIO-free; link.c calls inj_session_fill_tx()
// when it would otherwise stage an IDLE slot, and feeds observed telemetry in
// through the observe_* entry points.
//
// The optional bench-demo drift is intentionally static (a steady
// counter-drift, tunable below): it proves injection reaches live traffic, and
// a fixed value keeps the effect and the tests deterministic. Shipped images
// leave it off unless HURRA_DEMO is enabled at build time.

#ifndef INJ_SESSION_H
#define INJ_SESSION_H

#include <stdbool.h>
#include <stdint.h>

#include "hid_layout.h"
#include "injection_wire.h"

// How long descriptor traffic must be quiet, in retired slots (~8 kHz, so
// ~64 ms), before a device whose every completed descriptor was judged "not a
// mouse" is declared NO_MOUSE. The FPGA sends no "export finished" marker, and a
// composite device's mouse descriptor may still be in flight behind its
// keyboard's; declaring earlier would answer `nomouse` for a mouse.
#define INJ_SESSION_SETTLE_SLOTS 512u

// How long to wait for the FPGA's MAP_STATUS after MAP_COMMIT, in retired
// slots (~0.5 s). It normally answers within a few slots; a lost status frame
// would otherwise park the session in WAIT_COMMIT until the link dropped.
#define INJ_SESSION_COMMIT_TIMEOUT_SLOTS 4096u

// Steady injected deltas, added to every targeted report's X/Y. The bench demo
// opts into a slow up-and-left drift; production defaults to no unsolicited
// motion. Additive with per-field overflow rejection, so an out-of-range sum
// simply passes that report through.
#if HURRA_DEMO
#define INJ_SESSION_DEFAULT_X (-2)
#define INJ_SESSION_DEFAULT_Y (-2)
#else
#define INJ_SESSION_DEFAULT_X 0
#define INJ_SESSION_DEFAULT_Y 0
#endif

// Emit one RELATIVE every Nth fill_tx opportunity. At 8 kHz any sustained delta
// accumulates hard: a period of 4 would be ~2000 injections/s (~4000 counts/s per axis)
// and fling the cursor off-screen. Period 200 is ~40/s; when the bench demo is
// enabled, its -2 deltas give ~-80 counts/s per axis -- a gentle drift
// comparable to the slow-circle test mouse. The pace also applies to any drift
// a caller sets and remains far below the FPGA's one-deep command queue retire
// rate.
#define INJ_SESSION_DEFAULT_PACE 200u

// Which kind of command occupies the single request slot. All four share it
// because the FPGA's command queue is one deep.
#define INJ_SESSION_REQ_NONE 0u
#define INJ_SESSION_REQ_RELATIVE 1u
#define INJ_SESSION_REQ_BUTTONS 2u
#define INJ_SESSION_REQ_PHYSICAL_MASK 3u
#define INJ_SESSION_REQ_ABSOLUTE 4u

// Held pad channels in an ABSOLUTE, indexed by MAP_ENTRY_CHANNEL.
#define INJ_SESSION_PAD_CHANNELS 7u

// What the adopted layout is, as the console needs to know it. UNKNOWN until a
// verdict; NONE is the NO_MOUSE verdict (nothing injectable: a keyboard).
typedef enum {
    INJ_DEVICE_CLASS_UNKNOWN = 0,
    INJ_DEVICE_CLASS_NONE,
    INJ_DEVICE_CLASS_MOUSE,
    INJ_DEVICE_CLASS_PAD,
} inj_device_class_t;

typedef enum {
    INJ_PHASE_WAIT_LINK = 0,   // Transport down; nothing to send.
    INJ_PHASE_WAIT_DESCRIPTOR, // Up; no mouse layout offered yet, verdict pending.
    INJ_PHASE_NO_MOUSE,        // Every completed descriptor judged; none injectable.
    INJ_PHASE_WAIT_REPORT,     // Layout adopted; waiting for one of its reports.
    INJ_PHASE_SEND_BEGIN,      // Next fill emits MAP_BEGIN.
    INJ_PHASE_SEND_ENTRY,      // Next fill emits the entry at entry_cursor.
    INJ_PHASE_SEND_COMMIT,     // Next fill emits MAP_COMMIT.
    INJ_PHASE_WAIT_COMMIT,     // Awaiting MAP_STATUS commit acceptance.
    INJ_PHASE_INJECTING,       // Emitting RELATIVE motion.
} inj_phase_t;

typedef struct {
    inj_phase_t phase;

    // The device the session is working against. A DESCRIPTOR_FRAGMENT of
    // another generation means it re-enumerated: everything learned is dropped.
    // Reports of another generation are ignored (see adopt_generation).
    uint16_t descriptor_generation;
    bool have_generation;

    // The adopted layout (mouse or pad; layout.device_class says which) and
    // the interface it came from. Composite devices: the FIRST interface
    // offered with a layout wins -- link.c compiles mouse before pad, so a
    // device with both is a mouse.
    hid_layout_t layout;
    bool have_layout;
    uint8_t device_class;  // inj_device_class_t of `layout`; UNKNOWN until adopted
    // Descriptor-set slots (hid_descriptor_set.h), not interface numbers:
    uint8_t complete_mask;  // slots whose descriptor completed this generation
    uint8_t judged_mask;    // ... and have been offered a verdict
    uint16_t settle_slots;  // quiet descriptor traffic, while WAIT_DESCRIPTOR
    uint16_t commit_wait_slots;  // time in WAIT_COMMIT
    bool no_mouse_verdict;  // NO_MOUSE was reached this generation; kept across link drops

    // Addressing of the target report: the interface the layout came from, and
    // the endpoint its report was seen on (the descriptor does not say). The
    // report ID is the layout's.
    uint8_t interface_number;
    uint8_t endpoint_number;

    // The map being uploaded, built once per attempt (and its CRC with it).
    inj_map_entry_payload_t entries[HID_LAYOUT_MAX_FIELDS];
    uint8_t entry_count;
    uint32_t entries_crc32;

    // Map identity. map_generation is what we propose; it increments on every
    // (re)attempt so a retry can never be mistaken for the rejected map.
    uint16_t map_generation;
    uint16_t active_map_generation;

    // Sequencing. tx_frame_seq is the link-level frame sequence (slot byte 2)
    // and only advances on emitted command frames; IDLE keeps sequence 0 and is
    // filtered by the FPGA before its RX window. command_sequence is the
    // injection-level counter inside the RELATIVE payload.
    uint8_t tx_frame_seq;
    uint16_t command_sequence;
    uint8_t entry_cursor;

    // Injection pattern and pacing. inject_x/y of (0,0) silences the paced
    // RELATIVE entirely rather than emitting an additive no-op -- see
    // inj_session_set_drift.
    uint16_t pace_period;
    uint16_t pace_counter;
    int16_t inject_x;
    int16_t inject_y;

    // One-deep external command request: written by whoever drives injection
    // from outside (the foreground loop, via kmcmd) and consumed by
    // inj_session_fill_tx(), which runs in the 8 kHz RX ISR. It is ONE slot
    // because the FPGA's command queue is one deep, so a second pending
    // request would have nowhere to go; see inj_session_request_relative.
    //
    // This field is touched from two contexts. The writer must mask the
    // retirement interrupt around the whole request, because a request is only
    // consistent once every req_* field and the kind tag are written together.
    //
    // req_pending is a KIND, not a bitmask: all four request kinds share the
    // one slot, so at most one can ever be in flight and a bitmask would imply
    // otherwise.
    int16_t req_x;
    int16_t req_y;
    int16_t req_wheel;
    int16_t req_pan;
    uint64_t req_buttons;
    uint64_t req_button_mask;
    uint16_t req_hold_ms;
    int16_t req_abs_values[INJ_SESSION_PAD_CHANNELS];  // in the fields' logical units
    uint8_t req_abs_mask;
    uint8_t req_pending;  // INJ_SESSION_REQ_*

    // pad.hold: slots until fill_tx emits an ABSOLUTE with mask 0 by itself.
    // 0 = disarmed. Written by the foreground (masked), counted down in the
    // ISR; a pending request at expiry delays the release by one slot.
    uint32_t abs_release_slots;
    // The timer ran out while a request held the slot: the release goes out in
    // the first free one. Cleared with the timer.
    bool abs_release_due;

    // Slots to wait before uploading a map again, after the FPGA has rejected
    // INJ_SESSION_REJECT_LIMIT in a row. A map the bitstream does not
    // understand is rejected every time, and re-uploading on every report is a
    // tight loop that looks like "press something on the pad".
    uint32_t upload_backoff_slots;
    uint8_t consecutive_rejections;
    // The last MAP_STATUS rejection, for the console: INJ_MAP_STATUS_ERROR_*
    // and the entry it named. Valid when map_rejections != 0.
    uint8_t last_map_error;
    uint8_t last_map_error_entry;

    // Diagnostics (monotonic; cleared only by init).
    uint32_t requests_sent;
    uint32_t requests_refused;
    uint32_t maps_committed;
    uint32_t map_rejections;
    uint32_t relatives_sent;
    // The device's report was a different length from its descriptor's figure:
    // adopted when it still reaches every mapped field, refused otherwise. The
    // FPGA binds a layout only on an exact length match, so a silent mismatch
    // would be a map that commits and never applies.
    uint32_t length_overrides;
    uint32_t length_conflicts;
    // Requested wheel/pan components dropped because the mouse has no such axis.
    uint32_t axis_drops;
    // BUTTON_STATE / PHYSICAL_MASK requests dropped because the layout maps no
    // buttons.
    uint32_t button_drops;
    // MAP_COMMITs abandoned for want of a MAP_STATUS.
    uint32_t commit_timeouts;
    // ABSOLUTE frames emitted by the hold timer (not counted in requests_sent).
    uint32_t absolute_releases;

    // What the PC is being sent, read back from the layout's REPORT_FRAGMENT
    // telemetry (the FPGA taps the forwarded report, after injection and
    // PHYSICAL_MASK). Written in the ISR, read through link.c's masked
    // wrapper. obs_buttons bit n is button n+1; obs_sum_x/y are running
    // totals of the forwarded X/Y and wrap freely. Only fields inside the
    // first fragment (17 bytes) are read, which is every mouse report this
    // firmware's layouts accept in practice.
    uint32_t obs_buttons;
    int32_t obs_sum_x;
    int32_t obs_sum_y;
    uint32_t obs_reports;
} inj_session_t;

#define INJ_SESSION_REJECT_LIMIT 3u
#define INJ_SESSION_REJECT_BACKOFF_SLOTS 8000u  // 1 s of 125 us slots

// True while pad.hold's timer is armed or its release has yet to be emitted.
bool inj_session_absolute_release_pending(const inj_session_t *s);

// Reset to WAIT_LINK and load the default pattern/pacing.
void inj_session_init(inj_session_t *s);

// Transport up/down, driven from link.c's mcu_ready. A falling edge returns to
// WAIT_LINK and voids everything tied to the FPGA's session (map, sequences,
// queued request), since the FPGA tears both down with the link. The layout and
// the NO_MOUSE verdict are kept: the FPGA re-exports the same generation's
// descriptors on link-up, which are not new completions and are never
// re-judged. A rising edge resumes at WAIT_REPORT, NO_MOUSE or WAIT_DESCRIPTOR.
void inj_session_set_link(inj_session_t *s, bool up);

// Feed one observed FPGA->MCU telemetry frame. Non-matching phases ignore it.
void inj_session_observe_report(inj_session_t *s, const inj_report_fragment_payload_t *frag);
// The latest forwarded-report observation. False until a report of the
// adopted mouse layout has been seen this generation.
bool inj_session_observation(const inj_session_t *s, uint32_t *buttons, int32_t *sum_x,
                             int32_t *sum_y);
void inj_session_observe_map_status(inj_session_t *s, const inj_map_status_payload_t *status);

// One DESCRIPTOR_FRAGMENT was retired (ISR context) into descriptor-set slot
// `slot`. `complete_edge` is true when it completed that slot's descriptor
// (hid_descriptor_set_push()).
void inj_session_observe_descriptor(inj_session_t *s, uint16_t generation, uint8_t slot,
                                    bool complete_edge);

// Reconcile with what the descriptor set holds for `generation` (foreground,
// masked): `complete_now` has bit i set when slot i's descriptor is complete.
// A slot that is no longer complete stops counting as one the verdict must
// wait for, and loses any judgement it had.
void inj_session_sync_descriptors(inj_session_t *s, uint16_t generation, uint8_t complete_now);

// The foreground's verdict on one slot's compiled descriptor, which belongs to
// interface `interface_number`; call it with the retirement ISR masked.
// `layout` is NULL for "not injectable"; otherwise its device_class (MOUSE or
// PAD) is adopted with it. A verdict for any generation but the current one is
// stale and ignored.
void inj_session_offer_layout(inj_session_t *s, uint16_t generation, uint8_t slot,
                              uint8_t interface_number, const hid_layout_t *layout);

// Stage the next TX slot. Returns true and writes a command frame into `slot`
// when the session has one to send this slot; returns false when the caller
// should stage an IDLE keepalive instead.
bool inj_session_fill_tx(inj_session_t *s, uint8_t slot[INJ_FRAME_SIZE]);

// Queue one one-shot RELATIVE, to be emitted on the next TX slot ahead of the
// paced drift. Each argument is added to whatever the physical device reports
// on the same report, within the mapped field's logical range (at least
// +/-127 for X/Y, see hid_mouse_layout.c) -- an out-of-range sum is REJECTED by
// the engine and the report passes through unmodified, so an oversized value
// does not clip, it vanishes. A wheel or pan the mouse does not have is dropped
// at emission and counted in axis_drops. Callers must
// therefore split a large displacement into bounded steps; kmcmd.h explains the
// step cap it uses and why.
//
// Returns false, and queues nothing, when a request is already pending or the
// session is not INJECTING. Both are refusals rather than overwrites: the FPGA
// honours a command only while command_fresh holds (link up, session active,
// map committed, generation matching), and its queue is one deep. A caller that
// is draining a budget should keep the count and retry on its next step.
//
// Not reentrant, and the callers are in different contexts -- see req_pending.
bool inj_session_request_relative(inj_session_t *s, int16_t x, int16_t y,
                                  int16_t wheel, int16_t pan);

// Queue the injected button mask (BUTTON_STATE). `hold_ms` is 0 for a
// plain state change and non-zero for a click's press half -- it is the only
// self-timing field on this link, because engine.button_hold_ms is the
// ONLY hold_ms the gateware wires (RELATIVE's is defined in the contract
// and connected to nothing, so one RELATIVE affects exactly one report).
//
// A mask of 0 is a real command, not an empty one: it is how a held button is
// released. Unlike the RELATIVE path, this is never dropped as a no-op.
bool inj_session_request_buttons(inj_session_t *s, uint64_t mask, uint16_t hold_ms);

// Queue which of the REAL device's buttons are suppressed on the way to the PC
// (PHYSICAL_MASK). Buttons only -- the contract has no motion mask, which is
// why axis locks cannot be expressed on this link at all.
bool inj_session_request_physical_mask(inj_session_t *s, uint64_t button_mask);

// Queue the held pad vector (ABSOLUTE). `mask` bit k holds channel k at
// values[k], already scaled to that field's logical range by the caller (the
// link sink, which has the layout); a clear bit releases the channel and its
// value is ignored. Channels the layout does not map are dropped from the mask
// and counted in axis_drops. Mask 0 is a real command: it is how every channel
// is released. Refused unless the adopted layout is a pad. With `expect_hold`
// it is also refused once the pad.hold timer has stopped running: the caller
// built the vector on a hold that has since been released (or is about to
// be), and queueing it would re-hold those channels with no timer.
bool inj_session_request_absolute(inj_session_t *s, uint8_t mask,
                                  const int16_t values[INJ_SESSION_PAD_CHANNELS],
                                  bool expect_hold);

// Arm (or with 0, disarm) the release timer: after `slots` retired slots
// (125 us each) fill_tx emits an ABSOLUTE with mask 0 on its own. Refused
// unless INJECTING with a pad layout. Does not occupy the request slot.
bool inj_session_request_absolute_release_in(inj_session_t *s, uint32_t slots);

// True while a queued request has not yet been emitted. All four request kinds
// share the one slot, so this is what a caller checks before queuing any of
// them.
bool inj_session_pending_request(const inj_session_t *s);

// Replace the steady drift. (0,0) silences the paced RELATIVE completely
// instead of emitting a command whose every field adds zero: that would spend a
// slot and a command sequence number, and burn the FPGA's one-deep queue
// against an externally driven move that actually wants it. Requests are
// unaffected -- this silences the demo pattern, not the session.
void inj_session_set_drift(inj_session_t *s, int16_t x, int16_t y);

static inline inj_phase_t inj_session_phase(const inj_session_t *s)
{
    return s->phase;
}

// What is attached, as far as the session knows: UNKNOWN while the link is
// down or no verdict has landed, NONE on the NO_MOUSE verdict, else the
// adopted layout's class.
inj_device_class_t inj_session_device_class(const inj_session_t *s);

// The attached device is known to have nothing to inject into.
static inline bool inj_session_no_mouse(const inj_session_t *s)
{
    return inj_session_device_class(s) == INJ_DEVICE_CLASS_NONE;
}

#endif  // INJ_SESSION_H
