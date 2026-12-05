// Host test for src/inj_session.c -- the injection session state machine.
//
// It drives the FSM through the whole mandated lifecycle with fabricated
// telemetry and REAL compiled layouts (hid_mouse_layout.c over the fixtures in
// hid_fixtures.h), and checks: nothing is uploaded until a mouse layout is
// offered and one of its reports is seen; the map-upload frames come out in
// order (BEGIN, one ENTRY per field, COMMIT) with a monotonic link-level frame
// sequence and the golden entries CRC; RELATIVE motion only flows after a
// COMMIT_ACCEPTED and cites the active generation; keyboards and pads end in
// NO_MOUSE; pacing, rejection retry, re-enumeration and link-drop all behave.

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "hid_fixtures.h"
#include "hid_mouse_layout.h"
#include "hid_pad_layout.h"
#include "inj_command.h"
#include "inj_session.h"
#include "injection_wire.h"
#include "spi_frame.h"

// Pull the next TX frame; assert the session wants to send and it decodes.
static uint8_t next_frame(inj_session_t *s, uint8_t *type_out, uint8_t payload_out[INJ_FRAME_PAYLOAD_SIZE])
{
    uint8_t slot[INJ_FRAME_SIZE];
    assert(inj_session_fill_tx(s, slot));
    uint8_t type = 0u;
    uint8_t sequence = 0u;
    const uint8_t *payload = NULL;
    uint8_t length = 0u;
    assert(spi_frame_unpack(slot, &type, &sequence, &payload, &length) == SPI_FRAME_OK);
    assert(length == INJ_FRAME_PAYLOAD_SIZE);
    *type_out = type;
    memcpy(payload_out, payload, INJ_FRAME_PAYLOAD_SIZE);
    return sequence;
}

static void assert_idle(inj_session_t *s)
{
    uint8_t slot[INJ_FRAME_SIZE];
    assert(!inj_session_fill_tx(s, slot));
}

// A boot-mouse report's first fragment: [buttons, X, Y], generation 3.
static inj_report_fragment_payload_t boot_fragment(void)
{
    inj_report_fragment_payload_t frag;
    memset(&frag, 0, sizeof(frag));
    frag.descriptor_generation = 3u;
    frag.interface_number = 0u;
    frag.endpoint_number = 1u;
    frag.report_id = 0u;  // the FPGA reports 0 for every report until a map commits
    frag.offset = 0u;
    frag.total = 3u;
    return frag;
}

static hid_mouse_layout_t compiled(const uint8_t *descriptor, size_t length)
{
    hid_mouse_layout_t layout;
    assert(hid_mouse_compile(descriptor, length, &layout) == HID_MOUSE_OK);
    return layout;
}

// What link.c does when descriptor-set slot `slot`, holding interface `iface`
// of generation `gen`, completes and the foreground compiles it: one
// completion edge, then the verdict.
static void deliver_in_slot(inj_session_t *s, uint16_t gen, uint8_t slot, uint8_t iface,
                            const hid_mouse_layout_t *l)
{
    inj_session_observe_descriptor(s, gen, slot, true);
    inj_session_offer_layout(s, gen, slot, iface, l);
}

// The common case: interfaces numbered from 0 claim the slot of the same index.
static void deliver(inj_session_t *s, uint16_t gen, uint8_t iface, const hid_mouse_layout_t *l)
{
    deliver_in_slot(s, gen, iface, iface, l);
}

static void offer_boot_mouse(inj_session_t *s)
{
    const hid_mouse_layout_t layout =
        compiled(HID_FIXTURE_BOOT_MOUSE, sizeof(HID_FIXTURE_BOOT_MOUSE));
    deliver(s, 3u, 0u, &layout);
}

static inj_map_status_payload_t commit_status(uint16_t map_generation, uint8_t status)
{
    inj_map_status_payload_t st;
    memset(&st, 0, sizeof(st));
    st.descriptor_generation = 3u;
    st.map_generation = map_generation;
    st.active_map_generation = map_generation;
    st.status = status;
    st.error = INJ_MAP_STATUS_ERROR_NONE;
    return st;
}

// Run the boot-mouse upload -- BEGIN, three ENTRYs (X, Y, buttons), COMMIT --
// and assert every frame. Sequences start at `first_seq`.
static void run_upload_from(inj_session_t *s, uint8_t first_seq)
{
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];

    assert(next_frame(s, &type, p) == first_seq);
    assert(type == INJ_TYPE_MAP_BEGIN);
    inj_map_begin_payload_t begin;
    memcpy(&begin, p, sizeof(begin));
    assert(begin.entry_count == 3u);
    assert(begin.layout_count == 1u);
    assert(begin.descriptor_generation == 3u);

    inj_map_entry_payload_t entries[3];
    for (uint8_t i = 0u; i < 3u; ++i) {
        const uint8_t seq = next_frame(s, &type, p);
        assert(seq == (uint8_t)(first_seq + 1u + i));
        assert(type == INJ_TYPE_MAP_ENTRY);
        memcpy(&entries[i], p, sizeof(entries[i]));
        assert(entries[i].entry_index == i);
        assert(entries[i].report_length == 3u);
        assert(entries[i].endpoint_number == 1u);
    }
    // Byte 1 is X (offset 8), byte 2 is Y (offset 16), buttons 1-3 at bit 0.
    assert(entries[0].bit_offset == 8u && entries[0].usage == 0x30u);
    assert(entries[1].bit_offset == 16u && entries[1].usage == 0x31u);
    assert(entries[2].bit_offset == 0u && entries[2].usage == 1u && entries[2].bit_width == 3u);

    // MAP_BEGIN's crc32 must match the entries actually sent. For the first
    // map (generation 1) that is the golden value zlib.crc32 gives for exactly
    // these payloads -- see inj_map_build_test.c.
    assert(begin.entries_crc32 == inj_crc32((const uint8_t *)entries, sizeof(entries)));
    if (begin.map_generation == 1u) {
        assert(begin.entries_crc32 == 0xDD9D11D2u);
    }

    assert(next_frame(s, &type, p) == (uint8_t)(first_seq + 4u));
    assert(type == INJ_TYPE_MAP_COMMIT);
    inj_map_commit_payload_t commit;
    memcpy(&commit, p, sizeof(commit));
    assert(commit.entries_crc32 == begin.entries_crc32);
    assert(commit.map_generation == begin.map_generation);
    assert(commit.entry_count == 3u);
}

static void run_upload(inj_session_t *s)
{
    run_upload_from(s, 1u);
}

static void test_full_lifecycle(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_drift(&s, -2, -2);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_LINK);
    assert_idle(&s);

    inj_session_set_link(&s, true);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_DESCRIPTOR);
    assert_idle(&s);

    // A report before any verdict teaches nothing: the session cannot know
    // which bytes of it are a mouse's.
    inj_report_fragment_payload_t frag = boot_fragment();
    inj_session_observe_report(&s, &frag);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_DESCRIPTOR);

    offer_boot_mouse(&s);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);
    assert_idle(&s);

    inj_session_observe_report(&s, &frag);
    assert(inj_session_phase(&s) == INJ_PHASE_SEND_BEGIN);

    run_upload(&s);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_COMMIT);
    assert_idle(&s);  // nothing to send until the FPGA acks

    inj_map_status_payload_t ok = commit_status(1u, INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED);
    inj_session_observe_map_status(&s, &ok);
    assert(inj_session_phase(&s) == INJ_PHASE_INJECTING);
    assert(s.maps_committed == 1u);
    assert(s.active_map_generation == 1u);

    // Pacing: pace_period-1 idles, then one RELATIVE.
    for (uint8_t i = 0u; i < INJ_SESSION_DEFAULT_PACE - 1u; ++i) {
        assert_idle(&s);
    }
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    uint8_t seq = next_frame(&s, &type, p);
    assert(type == INJ_TYPE_RELATIVE);
    assert(seq == 6u);  // BEGIN, three ENTRYs, COMMIT used 1..5
    inj_relative_payload_t rel;
    memcpy(&rel, p, sizeof(rel));
    assert(rel.map_generation == 1u);
    assert(rel.command_sequence == 1u);
    assert(rel.endpoint_number == 1u);
    assert(rel.flags == (INJ_RELATIVE_FLAG_X | INJ_RELATIVE_FLAG_Y));
    assert(rel.x == -2);
    assert(rel.y == -2);
    assert(s.relatives_sent == 1u);

    // Second RELATIVE increments both the command and frame sequences.
    for (uint8_t i = 0u; i < INJ_SESSION_DEFAULT_PACE - 1u; ++i) {
        assert_idle(&s);
    }
    seq = next_frame(&s, &type, p);
    assert(type == INJ_TYPE_RELATIVE && seq == 7u);
    memcpy(&rel, p, sizeof(rel));
    assert(rel.command_sequence == 2u);
    assert(s.relatives_sent == 2u);
}

static void test_rejection_retries_with_new_generation(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    offer_boot_mouse(&s);
    inj_report_fragment_payload_t frag = boot_fragment();
    inj_session_observe_report(&s, &frag);
    run_upload(&s);  // map_generation == 1

    inj_map_status_payload_t bad = commit_status(1u, INJ_MAP_STATUS_STATUS_REJECTED);
    inj_session_observe_map_status(&s, &bad);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);
    assert(s.map_rejections == 1u);

    // Re-learn and re-upload: the retry must carry a fresh map_generation so the
    // FPGA cannot confuse it with the rejected one.
    inj_session_observe_report(&s, &frag);
    assert(inj_session_phase(&s) == INJ_PHASE_SEND_BEGIN);
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    inj_map_begin_payload_t begin;
    memcpy(&begin, p, sizeof(begin));
    assert(begin.map_generation == 2u);
}

// A link drop voids the FPGA-side session but not what was learned about the
// device: the FPGA re-exports the SAME generation's descriptors on link-up,
// and those are not new completions, so nothing would ever re-offer a layout.
static void test_link_drop_resumes_with_the_cached_layout(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    offer_boot_mouse(&s);
    inj_report_fragment_payload_t frag = boot_fragment();
    inj_session_observe_report(&s, &frag);
    run_upload(&s);
    inj_map_status_payload_t ok = commit_status(1u, INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED);
    inj_session_observe_map_status(&s, &ok);
    assert(inj_session_phase(&s) == INJ_PHASE_INJECTING);

    inj_session_set_link(&s, false);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_LINK);
    assert(s.active_map_generation == 0u);
    assert_idle(&s);
    inj_session_set_link(&s, true);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);

    // A live report re-uploads, with a fresh map generation.
    inj_session_observe_report(&s, &frag);
    assert(inj_session_phase(&s) == INJ_PHASE_SEND_BEGIN);
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    inj_map_begin_payload_t begin;
    memcpy(&begin, p, sizeof(begin));
    assert(type == INJ_TYPE_MAP_BEGIN && begin.map_generation == 2u);
}

// Drive a fresh session all the way to INJECTING with a committed boot map.
static void reach_injecting(inj_session_t *s)
{
    inj_session_init(s);
    inj_session_set_link(s, true);
    offer_boot_mouse(s);
    inj_report_fragment_payload_t frag = boot_fragment();
    inj_session_observe_report(s, &frag);
    run_upload(s);
    inj_map_status_payload_t ok = commit_status(1u, INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED);
    inj_session_observe_map_status(s, &ok);
    assert(inj_session_phase(s) == INJ_PHASE_INJECTING);
}

// The report-ID gaming mouse (ID 2, 16-bit X/Y, wheel, AC Pan, 5 buttons) on
// interface 1, endpoint 2, driven to INJECTING.
static inj_report_fragment_payload_t id_mouse_fragment(uint8_t first_byte)
{
    inj_report_fragment_payload_t frag;
    memset(&frag, 0, sizeof(frag));
    frag.descriptor_generation = 3u;
    frag.interface_number = 1u;
    frag.endpoint_number = 2u;
    frag.total = 8u;
    frag.data[0] = first_byte;  // the report ID, as the device sends it
    return frag;
}

static void drain_upload(inj_session_t *s)
{
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    do {
        (void)next_frame(s, &type, p);
    } while (type != INJ_TYPE_MAP_COMMIT);
}

static void reach_injecting_id_mouse(inj_session_t *s)
{
    inj_session_init(s);
    inj_session_set_link(s, true);
    const hid_mouse_layout_t layout =
        compiled(HID_FIXTURE_ID_MOUSE_16BIT, sizeof(HID_FIXTURE_ID_MOUSE_16BIT));
    deliver(s, 3u, 1u, &layout);
    inj_report_fragment_payload_t frag = id_mouse_fragment(2u);
    inj_session_observe_report(s, &frag);
    assert(inj_session_phase(s) == INJ_PHASE_SEND_BEGIN);
    drain_upload(s);
    inj_map_status_payload_t ok = commit_status(1u, INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED);
    inj_session_observe_map_status(s, &ok);
    assert(inj_session_phase(s) == INJ_PHASE_INJECTING);
}

// An externally requested one-shot must go out on the NEXT slot, not wait out
// the drift's pace period. kmcmd drains a move as a budget of bounded steps, so
// a queued step that sat behind 199 idle slots would make a large move take
// seconds for no reason.
static void test_requested_relative_preempts_the_paced_drift(void)
{
    inj_session_t s;
    reach_injecting(&s);
    inj_session_set_drift(&s, -2, -2);

    assert(inj_session_request_relative(&s, 64, -3, 0, 0));

    uint8_t type = 0u;
    uint8_t payload[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, payload);
    assert(type == INJ_TYPE_RELATIVE);

    inj_relative_payload_t rel;
    memcpy(&rel, payload, sizeof(rel));
    assert(rel.x == 64 && rel.y == -3);
    assert(rel.flags == (INJ_RELATIVE_FLAG_X | INJ_RELATIVE_FLAG_Y));

    // Consumed: the slot is free again and the drift resumes its pacing.
    assert(!inj_session_pending_request(&s));
    assert_idle(&s);
}

// Wheel and pan carry their own enable bits, and a field that is not being
// injected must not have its flag set -- the flags are what the engine reads to
// decide which fields to touch at all.
static void test_requested_wheel_sets_only_the_wheel_flag(void)
{
    inj_session_t s;
    reach_injecting_id_mouse(&s);

    assert(inj_session_request_relative(&s, 0, 0, -1, 0));

    uint8_t type = 0u;
    uint8_t payload[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, payload);
    inj_relative_payload_t rel;
    memcpy(&rel, payload, sizeof(rel));
    assert(rel.flags == INJ_RELATIVE_FLAG_WHEEL);
    assert(rel.wheel == -1 && rel.x == 0 && rel.y == 0);
}

// The FPGA's command queue is one deep. Refusing a second request rather than
// overwriting the first is what makes that depth visible to the caller, so a
// dropped step can be retried instead of silently vanishing.
static void test_second_request_is_refused_while_one_is_pending(void)
{
    inj_session_t s;
    reach_injecting(&s);

    assert(inj_session_request_relative(&s, 10, 0, 0, 0));
    assert(!inj_session_request_relative(&s, 20, 0, 0, 0));

    uint8_t type = 0u;
    uint8_t payload[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, payload);
    inj_relative_payload_t rel;
    memcpy(&rel, payload, sizeof(rel));
    assert(rel.x == 10);  // the first, not the second

    assert(inj_session_request_relative(&s, 20, 0, 0, 0));
}

// Before INJECTING the FPGA's command_fresh is false, so a queued command would
// be discarded at the far end. Refuse locally instead of emitting something that
// cannot be honoured.
static void test_request_is_refused_before_injecting(void)
{
    inj_session_t s;
    inj_session_init(&s);
    assert(!inj_session_request_relative(&s, 1, 1, 0, 0));

    inj_session_set_link(&s, true);
    assert(!inj_session_request_relative(&s, 1, 1, 0, 0));
    offer_boot_mouse(&s);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);
    assert(!inj_session_request_relative(&s, 1, 1, 0, 0));
}

// The FPGA tears down its session and RX sequence window with the link, so a
// queued count is void. Replaying it into a fresh session would be a stale move
// landing at an unpredictable time.
static void test_link_drop_discards_a_pending_request(void)
{
    inj_session_t s;
    reach_injecting(&s);

    assert(inj_session_request_relative(&s, 32, 32, 0, 0));
    assert(inj_session_pending_request(&s));

    inj_session_set_link(&s, false);
    assert(!inj_session_pending_request(&s));
    assert_idle(&s);
}

// A zero drift emits nothing. The paced RELATIVE exists to move the cursor; at
// (0,0) it is an additive no-op, and spending a slot and a command sequence on
// it would burn the FPGA's one-deep queue against an externally driven move.
static void test_zero_drift_emits_no_paced_relative(void)
{
    inj_session_t s;
    reach_injecting(&s);

    inj_session_set_drift(&s, 0, 0);
    for (uint32_t i = 0u; i < (INJ_SESSION_DEFAULT_PACE * 3u); i++) {
        assert_idle(&s);
    }

    // A request still goes out: only the drift is silenced, not the session.
    assert(inj_session_request_relative(&s, 5, 0, 0, 0));
    uint8_t type = 0u;
    uint8_t payload[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, payload);
    assert(type == INJ_TYPE_RELATIVE);
}

// Production defaults must not move a user's pointer. A mouse session remains
// fully injectable, but it emits no unsolicited paced RELATIVE commands until
// a caller explicitly enables drift.
static void test_default_drift_is_zero(void)
{
    inj_session_t s;
    inj_session_init(&s);
    assert(s.inject_x == 0 && s.inject_y == 0);

    reach_injecting(&s);
    assert(s.inject_x == 0 && s.inject_y == 0);
    for (uint32_t i = 0u; i < (INJ_SESSION_DEFAULT_PACE * 3u); i++) {
        assert_idle(&s);
    }
    assert(s.relatives_sent == 0u);
}

// A click's press half is an injected button mask with a hold; its release half
// is the same mask cleared. hold_ms is the one RELATIVE-adjacent field the
// gateware actually wires (engine.button_hold_ms at gateware.py:371 is the
// only hold_ms wiring in the whole design), so BUTTON_STATE is the only
// command on this link that can time anything for itself.
static void test_requested_buttons_emit_button_state(void)
{
    inj_session_t s;
    reach_injecting(&s);

    assert(inj_session_request_buttons(&s, 0x5u, 400u));

    uint8_t type = 0u;
    uint8_t payload[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, payload);
    assert(type == INJ_TYPE_BUTTON_STATE);

    inj_button_state_payload_t st;
    memcpy(&st, payload, sizeof(st));
    assert(st.buttons == 0x5u);
    assert(st.hold_ms == 400u);
    assert(st.map_generation == s.active_map_generation);
    assert(!inj_session_pending_request(&s));
}

// PHYSICAL_MASK suppresses the REAL device's buttons. It is buttons-only --
// there is no motion mask in the contract -- so this is the whole of what an
// axis lock would have needed and the reason axis locks are refused upstream.
static void test_requested_physical_mask_emits_physical_mask(void)
{
    inj_session_t s;
    reach_injecting(&s);

    assert(inj_session_request_physical_mask(&s, 0x3u));

    uint8_t type = 0u;
    uint8_t payload[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, payload);
    assert(type == INJ_TYPE_PHYSICAL_MASK);

    inj_physical_mask_payload_t mask;
    memcpy(&mask, payload, sizeof(mask));
    assert(mask.button_mask == 0x3u);
    assert(mask.map_generation == s.active_map_generation);
}

// There is ONE request slot, shared by all three kinds, because the FPGA's
// command queue is one deep. A pending motion step must therefore block a
// button request rather than the two coexisting -- otherwise a click and a move
// queued in the same pass would silently discard one of them.
static void test_one_request_slot_is_shared_across_kinds(void)
{
    inj_session_t s;
    reach_injecting(&s);

    assert(inj_session_request_relative(&s, 8, 0, 0, 0));
    assert(!inj_session_request_buttons(&s, 0x1u, 0u));
    assert(!inj_session_request_physical_mask(&s, 0x1u));

    uint8_t type = 0u;
    uint8_t payload[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, payload);
    assert(type == INJ_TYPE_RELATIVE);  // the motion step, not either mask

    assert(inj_session_request_buttons(&s, 0x1u, 0u));
}

// Releasing every button is a real command, not an empty one: the mask must go
// to zero on the wire or the button stays held. This is the one place the
// "all fields zero is a no-op, drop it" rule from the RELATIVE path must NOT
// apply, so it is pinned separately.
static void test_zero_button_mask_is_still_emitted(void)
{
    inj_session_t s;
    reach_injecting(&s);

    assert(inj_session_request_buttons(&s, 0x1u, 0u));
    uint8_t type = 0u;
    uint8_t payload[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, payload);
    assert(type == INJ_TYPE_BUTTON_STATE);

    assert(inj_session_request_buttons(&s, 0x0u, 0u));
    (void)next_frame(&s, &type, payload);
    assert(type == INJ_TYPE_BUTTON_STATE);
    inj_button_state_payload_t st;
    memcpy(&st, payload, sizeof(st));
    assert(st.buttons == 0u);
}

// --- descriptor-compiled targeting --------------------------------------------

static void tick(inj_session_t *s, uint32_t slots)
{
    for (uint32_t i = 0u; i < slots; ++i) {
        assert_idle(s);
    }
}

// A keyboard alone: its descriptor completes, is judged not-a-mouse, and once
// descriptor traffic has been quiet for the settle window the session says so.
// Its reports never start an upload -- which is the bug this exists to fix: a
// boot map over a keyboard report put injected Y in the first key slot.
static void test_keyboard_only_device_becomes_no_mouse(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    deliver(&s, 3u, 0u, NULL);

    inj_report_fragment_payload_t key = boot_fragment();
    key.total = 8u;
    inj_session_observe_report(&s, &key);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_DESCRIPTOR);

    tick(&s, INJ_SESSION_SETTLE_SLOTS - 1u);
    assert(!inj_session_no_mouse(&s));
    tick(&s, 1u);
    assert(inj_session_no_mouse(&s));
    assert(!inj_session_request_relative(&s, 5, 0, 0, 0));
    inj_session_observe_report(&s, &key);
    assert(inj_session_no_mouse(&s));
}

// No verdict while a completed descriptor is still being compiled: the
// foreground may lag the timer, and the unjudged one may be the mouse.
static void test_no_verdict_while_a_completed_descriptor_is_unjudged(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    deliver(&s, 3u, 0u, NULL);
    inj_session_observe_descriptor(&s, 3u, 1u, true);  // completed, not yet offered
    tick(&s, INJ_SESSION_SETTLE_SLOTS * 4u);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_DESCRIPTOR);
}

// Any descriptor fragment restarts the quiet window: an export still in flight
// is not "done".
static void test_descriptor_traffic_restarts_the_settle_window(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    deliver(&s, 3u, 0u, NULL);
    tick(&s, INJ_SESSION_SETTLE_SLOTS - 1u);
    inj_session_observe_descriptor(&s, 3u, 1u, false);  // interface 1 still arriving
    tick(&s, INJ_SESSION_SETTLE_SLOTS - 1u);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_DESCRIPTOR);
    tick(&s, 1u);
    assert(inj_session_no_mouse(&s));
}

// Composite device: a keyboard on interface 0, the mouse on interface 1. The
// map targets interface 1 and the endpoint seen on ITS reports; the keyboard's
// reports teach nothing.
static void test_composite_device_targets_the_mouse_interface(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    deliver(&s, 3u, 0u, NULL);
    const hid_mouse_layout_t mouse =
        compiled(HID_FIXTURE_BOOT_MOUSE, sizeof(HID_FIXTURE_BOOT_MOUSE));
    deliver(&s, 3u, 1u, &mouse);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);

    inj_report_fragment_payload_t key = boot_fragment();
    key.total = 8u;
    inj_session_observe_report(&s, &key);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);

    inj_report_fragment_payload_t move = boot_fragment();
    move.interface_number = 1u;
    move.endpoint_number = 2u;
    inj_session_observe_report(&s, &move);
    assert(inj_session_phase(&s) == INJ_PHASE_SEND_BEGIN);

    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    (void)next_frame(&s, &type, p);
    inj_map_entry_payload_t entry;
    memcpy(&entry, p, sizeof(entry));
    assert(type == INJ_TYPE_MAP_ENTRY);
    assert(entry.interface_number == 1u && entry.endpoint_number == 2u);
}

// Interface numbers are not slot indices: a keyboard numbered 2 claimed slot 0
// and the mouse numbered 5 slot 1. Maps and the report match carry the real
// number, 5.
static void test_a_mouse_numbered_beyond_the_slot_count_is_targeted(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    deliver_in_slot(&s, 3u, 0u, 2u, NULL);
    const hid_mouse_layout_t mouse =
        compiled(HID_FIXTURE_BOOT_MOUSE, sizeof(HID_FIXTURE_BOOT_MOUSE));
    deliver_in_slot(&s, 3u, 1u, 5u, &mouse);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);

    inj_report_fragment_payload_t move = boot_fragment();
    move.interface_number = 5u;
    move.endpoint_number = 6u;
    inj_session_observe_report(&s, &move);
    assert(inj_session_phase(&s) == INJ_PHASE_SEND_BEGIN);

    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    (void)next_frame(&s, &type, p);
    inj_map_entry_payload_t entry;
    memcpy(&entry, p, sizeof(entry));
    assert(type == INJ_TYPE_MAP_ENTRY);
    assert(entry.interface_number == 5u && entry.endpoint_number == 6u);
}

// A mouse whose descriptor completes after the settle window (a slow composite
// export) still gets its map: NO_MOUSE is a verdict on what has arrived.
static void test_a_late_mouse_overturns_no_mouse(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    deliver(&s, 3u, 0u, NULL);
    tick(&s, INJ_SESSION_SETTLE_SLOTS);
    assert(inj_session_no_mouse(&s));

    const hid_mouse_layout_t mouse =
        compiled(HID_FIXTURE_BOOT_MOUSE, sizeof(HID_FIXTURE_BOOT_MOUSE));
    deliver(&s, 3u, 1u, &mouse);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);
}

// Re-enumeration (a new descriptor generation on a DESCRIPTOR_FRAGMENT) drops
// the layout, the committed map and any queued request; a verdict still in
// flight for the OLD generation is ignored when it lands.
static void test_new_generation_drops_everything(void)
{
    inj_session_t s;
    reach_injecting(&s);
    assert(inj_session_request_relative(&s, 4, 4, 0, 0));

    inj_session_observe_descriptor(&s, 4u, 0u, false);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_DESCRIPTOR);
    assert(s.active_map_generation == 0u);
    assert(!inj_session_pending_request(&s));
    assert(!s.have_layout);

    const hid_mouse_layout_t mouse =
        compiled(HID_FIXTURE_BOOT_MOUSE, sizeof(HID_FIXTURE_BOOT_MOUSE));
    inj_session_offer_layout(&s, 3u, 0u, 0u, &mouse);  // stale: generation 3
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_DESCRIPTOR);
    deliver(&s, 4u, 0u, &mouse);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);
}

// A report-ID mouse: only reports carrying ITS ID start the upload, and every
// command cites that ID.
static void test_report_id_mouse_is_addressed_by_its_id(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    const hid_mouse_layout_t layout =
        compiled(HID_FIXTURE_ID_MOUSE_16BIT, sizeof(HID_FIXTURE_ID_MOUSE_16BIT));
    deliver(&s, 3u, 1u, &layout);

    inj_report_fragment_payload_t other = id_mouse_fragment(1u);  // another report ID
    inj_session_observe_report(&s, &other);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);

    inj_report_fragment_payload_t mine = id_mouse_fragment(2u);
    inj_session_observe_report(&s, &mine);
    assert(inj_session_phase(&s) == INJ_PHASE_SEND_BEGIN);

    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    inj_map_begin_payload_t begin;
    memcpy(&begin, p, sizeof(begin));
    assert(begin.entry_count == 5u);
    for (uint8_t i = 0u; i < 5u; ++i) {
        (void)next_frame(&s, &type, p);
        inj_map_entry_payload_t entry;
        memcpy(&entry, p, sizeof(entry));
        assert(entry.report_id == 2u && entry.report_length == 8u);
    }
    (void)next_frame(&s, &type, p);
    assert(type == INJ_TYPE_MAP_COMMIT);
    inj_map_status_payload_t ok = commit_status(1u, INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED);
    inj_session_observe_map_status(&s, &ok);

    assert(inj_session_request_relative(&s, 3, 0, 0, 0));
    (void)next_frame(&s, &type, p);
    inj_relative_payload_t rel;
    memcpy(&rel, p, sizeof(rel));
    assert(rel.report_id == 2u && rel.interface_number == 1u && rel.endpoint_number == 2u);
}

// The FPGA binds a layout only on an exact report length. A device sending more
// than its descriptor declares still reaches every mapped field, so its real
// length is adopted and counted; one sending too little to reach them is not
// mapped at all.
static void test_report_length_override_and_conflict(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    offer_boot_mouse(&s);
    inj_report_fragment_payload_t longer = boot_fragment();
    longer.total = 4u;
    inj_session_observe_report(&s, &longer);
    assert(inj_session_phase(&s) == INJ_PHASE_SEND_BEGIN);
    assert(s.length_overrides == 1u);
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    (void)next_frame(&s, &type, p);
    inj_map_entry_payload_t entry;
    memcpy(&entry, p, sizeof(entry));
    assert(entry.report_length == 4u);

    inj_session_init(&s);
    inj_session_set_link(&s, true);
    offer_boot_mouse(&s);
    inj_report_fragment_payload_t shorter = boot_fragment();
    shorter.total = 2u;
    inj_session_observe_report(&s, &shorter);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);
    assert(s.length_conflicts == 1u);
}

// A wheel request against a mouse with no wheel cannot be honoured; the wheel
// part is dropped (and counted) rather than sent as a command the map does
// not cover, while any X/Y in the same request still goes out.
static void test_wheel_on_a_wheelless_mouse_is_dropped(void)
{
    inj_session_t s;
    reach_injecting(&s);  // boot mouse: X, Y, buttons
    inj_session_set_drift(&s, 0, 0);

    assert(inj_session_request_relative(&s, 0, 0, 1, 0));
    assert_idle(&s);
    assert(s.axis_drops == 1u);

    assert(inj_session_request_relative(&s, 5, 0, 1, 0));
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    inj_relative_payload_t rel;
    memcpy(&rel, p, sizeof(rel));
    assert(rel.flags == INJ_RELATIVE_FLAG_X && rel.x == 5);
    assert(s.axis_drops == 2u);
}

// NO_MOUSE survives a link bounce: the re-exported descriptors are the same
// generation and are never re-judged, so the verdict must be kept.
static void test_no_mouse_survives_a_link_bounce(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    deliver(&s, 3u, 0u, NULL);
    tick(&s, INJ_SESSION_SETTLE_SLOTS);
    assert(inj_session_no_mouse(&s));
    inj_session_set_link(&s, false);
    assert(!inj_session_no_mouse(&s));
    inj_session_set_link(&s, true);
    assert(inj_session_no_mouse(&s));
}

// A NO_MOUSE verdict belongs to one device. Replace the keyboard with a mouse
// (a new generation) and bounce the link before its descriptor arrives: the
// session must be waiting for that descriptor, not repeating the old verdict.
static void test_no_mouse_verdict_dies_with_its_generation(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    deliver(&s, 3u, 0u, NULL);
    tick(&s, INJ_SESSION_SETTLE_SLOTS);
    assert(inj_session_no_mouse(&s));

    inj_session_observe_descriptor(&s, 4u, 0u, false);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_DESCRIPTOR);
    inj_session_set_link(&s, false);
    inj_session_set_link(&s, true);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_DESCRIPTOR);
}

// Reports never move the session's generation; descriptors do. A stale report
// of the previous device must not throw away the current layout -- nothing
// would ever re-offer it, because the descriptor set already holds those
// descriptors complete and the FPGA exports them once. And a new device's
// reports arriving ahead of its descriptors change nothing until they do.
static void test_reports_of_another_generation_are_ignored(void)
{
    inj_session_t s;
    reach_injecting(&s);  // generation 3

    inj_report_fragment_payload_t stale = boot_fragment();
    stale.descriptor_generation = 2u;
    inj_session_observe_report(&s, &stale);
    assert(inj_session_phase(&s) == INJ_PHASE_INJECTING && s.have_layout);

    inj_report_fragment_payload_t early = boot_fragment();
    early.descriptor_generation = 4u;
    inj_session_observe_report(&s, &early);
    assert(inj_session_phase(&s) == INJ_PHASE_INJECTING && s.have_layout);

    // Before any descriptor at all, a report teaches nothing either.
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    inj_session_observe_report(&s, &early);
    assert(!s.have_generation);
}

// The set can lose a completed descriptor (a discard) without the FPGA ever
// resending it. link.c reconciles the session with what the set actually holds;
// a withdrawn, never-judged interface must not hold the verdict back forever.
static void test_a_withdrawn_descriptor_does_not_block_the_verdict(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    deliver(&s, 3u, 0u, NULL);
    inj_session_observe_descriptor(&s, 3u, 1u, true);  // complete, never judged
    tick(&s, INJ_SESSION_SETTLE_SLOTS * 2u);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_DESCRIPTOR);

    inj_session_sync_descriptors(&s, 3u, 0x01u);  // interface 1 no longer complete
    tick(&s, INJ_SESSION_SETTLE_SLOTS);
    assert(inj_session_no_mouse(&s));

    // A sync for another generation is not about this device.
    inj_session_t t;
    inj_session_init(&t);
    inj_session_set_link(&t, true);
    deliver(&t, 3u, 0u, NULL);
    inj_session_observe_descriptor(&t, 3u, 1u, true);
    inj_session_sync_descriptors(&t, 9u, 0x01u);
    tick(&t, INJ_SESSION_SETTLE_SLOTS * 2u);
    assert(inj_session_phase(&t) == INJ_PHASE_WAIT_DESCRIPTOR);
}

// A lost MAP_STATUS must not park the session forever: after the commit
// timeout it retries with a fresh map generation, and the late answer for the
// abandoned one is ignored.
static void test_commit_timeout_retries_with_a_new_generation(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    offer_boot_mouse(&s);
    inj_report_fragment_payload_t frag = boot_fragment();
    inj_session_observe_report(&s, &frag);
    run_upload(&s);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_COMMIT);

    tick(&s, INJ_SESSION_COMMIT_TIMEOUT_SLOTS - 1u);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_COMMIT);
    tick(&s, 1u);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);
    assert(s.commit_timeouts == 1u);

    inj_map_status_payload_t late = commit_status(1u, INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED);
    inj_session_observe_map_status(&s, &late);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);

    inj_session_observe_report(&s, &frag);
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    inj_map_begin_payload_t begin;
    memcpy(&begin, p, sizeof(begin));
    assert(type == INJ_TYPE_MAP_BEGIN && begin.map_generation == 2u);
}

// A mouse whose layout maps no buttons has nothing a BUTTON_STATE or
// PHYSICAL_MASK could act on. Such a request is dropped at emission and
// counted, like an unsupported axis -- not refused, because kmcmd treats a
// refusal as "not now" and would retry it forever.
static void test_button_requests_on_a_buttonless_mouse_are_dropped(void)
{
    static const uint8_t axes_only[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01,
        0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
        0xC0,
    };
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    const hid_mouse_layout_t layout = compiled(axes_only, sizeof(axes_only));
    deliver(&s, 3u, 0u, &layout);
    inj_report_fragment_payload_t frag = boot_fragment();
    frag.total = 2u;
    inj_session_observe_report(&s, &frag);
    drain_upload(&s);
    inj_map_status_payload_t ok = commit_status(1u, INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED);
    inj_session_observe_map_status(&s, &ok);
    assert(inj_session_phase(&s) == INJ_PHASE_INJECTING);
    inj_session_set_drift(&s, 0, 0);

    assert(inj_session_request_buttons(&s, 0x1u, 0u));
    assert_idle(&s);
    assert(inj_session_request_physical_mask(&s, 0x1u));
    assert_idle(&s);
    assert(s.button_drops == 2u);
}

// --- pad layouts ---------------------------------------------------------------

// The DS4-shaped pad on interface 3, endpoint 4: report ID 1, 64 bytes.
static inj_report_fragment_payload_t pad_fragment(void)
{
    inj_report_fragment_payload_t frag;
    memset(&frag, 0, sizeof(frag));
    frag.descriptor_generation = 3u;
    frag.interface_number = 3u;
    frag.endpoint_number = 4u;
    frag.total = 64u;
    frag.data[0] = 1u;  // the report ID, as the device sends it
    return frag;
}

static void offer_pad(inj_session_t *s)
{
    hid_layout_t layout;
    assert(hid_pad_compile(HID_FIXTURE_GAMEPAD_DS4_SHAPED, sizeof(HID_FIXTURE_GAMEPAD_DS4_SHAPED),
                           &layout) == HID_PAD_OK);
    deliver(s, 3u, 3u, &layout);
}

// A pad map is NATIVE_ONLY, in BEGIN and mirrored into COMMIT; its entries are
// the compiled layout's eight.
static void reach_injecting_pad(inj_session_t *s)
{
    inj_session_init(s);
    inj_session_set_link(s, true);
    offer_pad(s);
    assert(inj_session_device_class(s) == INJ_DEVICE_CLASS_PAD);
    inj_report_fragment_payload_t frag = pad_fragment();
    inj_session_observe_report(s, &frag);
    assert(inj_session_phase(s) == INJ_PHASE_SEND_BEGIN);

    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(s, &type, p);
    assert(type == INJ_TYPE_MAP_BEGIN);
    inj_map_begin_payload_t begin;
    memcpy(&begin, p, sizeof(begin));
    assert(begin.flags == INJ_MAP_FLAG_NATIVE_ONLY);
    assert(begin.entry_count == 8u);
    for (uint8_t i = 0u; i < 8u; ++i) {
        (void)next_frame(s, &type, p);
        assert(type == INJ_TYPE_MAP_ENTRY);
        inj_map_entry_payload_t entry;
        memcpy(&entry, p, sizeof(entry));
        assert(entry.report_id == 1u && entry.report_length == 64u);
        assert(entry.interface_number == 3u && entry.endpoint_number == 4u);
    }
    (void)next_frame(s, &type, p);
    assert(type == INJ_TYPE_MAP_COMMIT);
    inj_map_commit_payload_t commit;
    memcpy(&commit, p, sizeof(commit));
    assert(commit.flags == INJ_MAP_FLAG_NATIVE_ONLY);
    assert(commit.entries_crc32 == begin.entries_crc32);

    inj_map_status_payload_t ok = commit_status(1u, INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED);
    inj_session_observe_map_status(s, &ok);
    assert(inj_session_phase(s) == INJ_PHASE_INJECTING);
}

static void test_pad_map_is_native_only_and_a_mouse_map_is_not(void)
{
    inj_session_t s;
    reach_injecting_pad(&s);

    inj_session_t m;
    reach_injecting(&m);  // run_upload asserted the boot mouse's entries
    assert(inj_session_device_class(&m) == INJ_DEVICE_CLASS_MOUSE);
    // The mouse's BEGIN carried flags 0: re-run its upload and look.
    inj_session_init(&m);
    inj_session_set_link(&m, true);
    offer_boot_mouse(&m);
    inj_report_fragment_payload_t frag = boot_fragment();
    inj_session_observe_report(&m, &frag);
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&m, &type, p);
    inj_map_begin_payload_t begin;
    memcpy(&begin, p, sizeof(begin));
    assert(type == INJ_TYPE_MAP_BEGIN && begin.flags == 0u);
}

// The demo drift is RELATIVE(X|Y); a pad map cannot carry it. With a pad
// adopted the session stays silent across many pace periods.
static void test_drift_is_silent_on_a_pad(void)
{
    inj_session_t s;
    reach_injecting_pad(&s);
    inj_session_set_drift(&s, -2, -2);
    assert(s.inject_x == -2 && s.inject_y == -2);
    tick(&s, INJ_SESSION_DEFAULT_PACE * 3u);
    assert(s.relatives_sent == 0u);
}

// A pad's LX/LY/RX/RY kinds alias the mouse X/Y/WHEEL/PAN kind numbers. A
// RELATIVE request must be refused before that alias can create a frame which
// the pad's NATIVE_ONLY map cannot carry.
static void test_relative_requests_are_refused_on_a_pad(void)
{
    inj_session_t s;
    reach_injecting_pad(&s);

    assert(!inj_session_request_relative(&s, 1, 2, 3, 4));
    assert(s.requests_refused == 1u);
    assert(!inj_session_pending_request(&s));
    tick(&s, INJ_SESSION_DEFAULT_PACE * 3u);
}

// request_absolute emits one ABSOLUTE citing the active generation, with the
// mask and seven values as given, and advances command_sequence.
static void test_requested_absolute_emits_absolute(void)
{
    inj_session_t s;
    reach_injecting_pad(&s);

    const int16_t values[INJ_SESSION_PAD_CHANNELS] = {200, 0, 0, 0, 0, 0, 8};
    assert(inj_session_request_absolute(&s, INJ_ABSOLUTE_FLAG_LX | INJ_ABSOLUTE_FLAG_HAT, values, false));
    assert(inj_session_pending_request(&s));

    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    const uint8_t seq = next_frame(&s, &type, p);
    assert(type == INJ_TYPE_ABSOLUTE);
    assert(seq == 11u);  // BEGIN, eight ENTRYs, COMMIT used 1..10
    inj_absolute_payload_t abs;
    memcpy(&abs, p, sizeof(abs));
    assert(abs.lease_generation == 1u && abs.map_generation == 1u);
    assert(abs.command_sequence == 1u);
    assert(abs.hold_ms == 0u);
    assert(abs.interface_number == 3u && abs.endpoint_number == 4u && abs.report_id == 1u);
    assert(abs.flags == (INJ_ABSOLUTE_FLAG_LX | INJ_ABSOLUTE_FLAG_HAT));
    assert(abs.lx == 200 && abs.ly == 0 && abs.hat == 8);
    assert(s.command_sequence == 1u && s.requests_sent == 1u);
    assert(!inj_session_pending_request(&s));

    // Mask 0 is a real command: the release goes out.
    assert(inj_session_request_absolute(&s, 0u, values, false));
    (void)next_frame(&s, &type, p);
    memcpy(&abs, p, sizeof(abs));
    assert(type == INJ_TYPE_ABSOLUTE && abs.flags == 0u && abs.command_sequence == 2u);

    // The one request slot is shared with the other kinds.
    assert(inj_session_request_absolute(&s, INJ_ABSOLUTE_FLAG_LY, values, false));
    assert(!inj_session_request_buttons(&s, 0x1u, 0u));
    assert(!inj_session_request_absolute(&s, INJ_ABSOLUTE_FLAG_LY, values, false));
}

// A channel the layout does not carry is dropped from the mask and counted; a
// mouse layout refuses the request outright.
static void test_absolute_drops_unmapped_channels_and_refuses_on_a_mouse(void)
{
    inj_session_t s;
    reach_injecting_pad(&s);
    // Remove the hat from the adopted layout's channel set to simulate a pad
    // without one (the map was built before; only the request filter reads axes).
    s.layout.axes = (uint8_t)(s.layout.axes & ~HID_LAYOUT_AXIS_BIT(HID_PAD_KIND_HAT));
    const int16_t values[INJ_SESSION_PAD_CHANNELS] = {1, 2, 3, 4, 5, 6, 7};
    assert(inj_session_request_absolute(&s, INJ_ABSOLUTE_FLAG_RX | INJ_ABSOLUTE_FLAG_HAT, values, false));
    assert(s.axis_drops == 1u);
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    inj_absolute_payload_t abs;
    memcpy(&abs, p, sizeof(abs));
    assert(abs.flags == INJ_ABSOLUTE_FLAG_RX);

    inj_session_t m;
    reach_injecting(&m);
    assert(!inj_session_request_absolute(&m, INJ_ABSOLUTE_FLAG_LX, values, false));
    assert(m.requests_refused == 1u);
    assert(!inj_session_request_absolute_release_in(&m, 8u));
}

// pad.hold: release_in(3) emits ABSOLUTE flags 0 on the third fill, with no
// request occupying the slot.
static void test_release_timer_emits_mask_zero_when_it_expires(void)
{
    inj_session_t s;
    reach_injecting_pad(&s);
    assert(inj_session_request_absolute_release_in(&s, 3u));
    assert(!inj_session_pending_request(&s));  // the timer is not a request
    assert_idle(&s);
    assert_idle(&s);
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    inj_absolute_payload_t abs;
    memcpy(&abs, p, sizeof(abs));
    assert(type == INJ_TYPE_ABSOLUTE && abs.flags == 0u);
    assert(abs.lx == 0 && abs.hat == 0);
    assert(abs.command_sequence == 1u);
    assert(s.absolute_releases == 1u && s.requests_sent == 0u);
    assert(s.abs_release_slots == 0u);
    tick(&s, 4u);  // disarmed: nothing more

    // release_in(0) disarms; a link drop disarms too.
    assert(inj_session_request_absolute_release_in(&s, 5u));
    assert(inj_session_request_absolute_release_in(&s, 0u));
    tick(&s, 8u);
    assert(inj_session_request_absolute_release_in(&s, 5u));
    inj_session_set_link(&s, false);
    assert(s.abs_release_slots == 0u);
}

// A newly accepted explicit vector owns the ABSOLUTE state, so it supersedes
// an older timed release instead of being cleared a few fills later.
static void test_explicit_absolute_supersedes_pending_release_timer(void)
{
    inj_session_t s;
    reach_injecting_pad(&s);
    assert(inj_session_request_absolute_release_in(&s, 3u));

    const int16_t values[INJ_SESSION_PAD_CHANNELS] = {9, 0, 0, 0, 0, 0, 0};
    assert(inj_session_request_absolute(&s, INJ_ABSOLUTE_FLAG_LX, values, false));
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    (void)next_frame(&s, &type, p);
    inj_absolute_payload_t abs;
    memcpy(&abs, p, sizeof(abs));
    assert(type == INJ_TYPE_ABSOLUTE && abs.flags == INJ_ABSOLUTE_FLAG_LX);
    assert(abs.lx == 9);

    tick(&s, 4u);
    assert(s.requests_sent == 1u);
    assert(s.absolute_releases == 0u);
}

// The timer counts retired slots, not free ones, and the release goes out in
// the slot the timer runs out, ahead of a queued request. Behind requests, a
// steady stream of pad.btn kept the axes held for as long as it lasted.
static void test_release_timer_is_not_starved_by_requests(void)
{
    inj_session_t s;
    reach_injecting_pad(&s);
    assert(inj_session_request_absolute_release_in(&s, 3u));
    assert(inj_session_absolute_release_pending(&s));

    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];
    for (uint32_t i = 0u; i < 2u; ++i) {
        assert(inj_session_request_buttons(&s, (uint64_t)(i & 1u), 0u));
        (void)next_frame(&s, &type, p);
        assert(type == INJ_TYPE_BUTTON_STATE);
    }
    // Third slot: the timer runs out with a button request queued.
    assert(inj_session_request_buttons(&s, 1u, 0u));
    (void)next_frame(&s, &type, p);
    inj_absolute_payload_t abs;
    memcpy(&abs, p, sizeof(abs));
    assert(type == INJ_TYPE_ABSOLUTE && abs.flags == 0u);
    assert(s.absolute_releases == 1u);
    assert(!inj_session_absolute_release_pending(&s));
    // The request kept its place and goes out next.
    (void)next_frame(&s, &type, p);
    assert(type == INJ_TYPE_BUTTON_STATE);
    tick(&s, 4u);
    assert(s.absolute_releases == 1u);
}

// kmcmd builds a setter's vector on a hold it read as running. If the release
// went out between that read and the enqueue, the vector would re-hold the
// released channels with no timer, so it is refused; without the expectation,
// or while the timer still runs, it is taken.
static void test_absolute_built_on_an_ended_hold_is_refused(void)
{
    inj_session_t s;
    reach_injecting_pad(&s);
    const int16_t values[INJ_SESSION_PAD_CHANNELS] = {9, 5, 0, 0, 0, 0, 0};
    uint8_t type = 0u;
    uint8_t p[INJ_FRAME_PAYLOAD_SIZE];

    assert(inj_session_request_absolute_release_in(&s, 2u));
    assert(inj_session_request_absolute(&s, INJ_ABSOLUTE_FLAG_LX, values, true));
    (void)next_frame(&s, &type, p);
    assert(type == INJ_TYPE_ABSOLUTE);

    assert(inj_session_request_absolute_release_in(&s, 1u));
    (void)next_frame(&s, &type, p);  // the release
    assert(s.absolute_releases == 1u);
    assert(!inj_session_request_absolute(&s, INJ_ABSOLUTE_FLAG_LX | INJ_ABSOLUTE_FLAG_LY, values,
                                         true));
    assert(!inj_session_pending_request(&s));
    assert(inj_session_request_absolute(&s, INJ_ABSOLUTE_FLAG_LY, values, false));
}

// A map the bitstream cannot accept is rejected every time. After
// INJ_SESSION_REJECT_LIMIT in a row the session stops re-uploading on every
// report and waits out a backoff, keeping the error for the console.
static void test_repeated_rejection_backs_off_and_records_the_error(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    offer_boot_mouse(&s);
    inj_report_fragment_payload_t frag = boot_fragment();

    for (uint16_t generation = 1u; generation <= INJ_SESSION_REJECT_LIMIT; ++generation) {
        inj_session_observe_report(&s, &frag);
        assert(inj_session_phase(&s) == INJ_PHASE_SEND_BEGIN);
        run_upload_from(&s, (uint8_t)(1u + (generation - 1u) * 5u));  // five frames per upload
        inj_map_status_payload_t bad = commit_status(generation, INJ_MAP_STATUS_STATUS_REJECTED);
        bad.error = INJ_MAP_STATUS_ERROR_UNSUPPORTED_FIELD;
        bad.entry_index = 2u;
        inj_session_observe_map_status(&s, &bad);
        assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);
    }
    assert(s.map_rejections == INJ_SESSION_REJECT_LIMIT);
    assert(s.last_map_error == INJ_MAP_STATUS_ERROR_UNSUPPORTED_FIELD);
    assert(s.last_map_error_entry == 2u);

    // Backing off: reports no longer start an upload...
    inj_session_observe_report(&s, &frag);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);
    uint8_t slot[INJ_FRAME_SIZE];
    for (uint32_t i = 0u; i < INJ_SESSION_REJECT_BACKOFF_SLOTS - 1u; ++i) {
        (void)inj_session_fill_tx(&s, slot);
    }
    inj_session_observe_report(&s, &frag);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);
    // ...until the backoff has run out.
    (void)inj_session_fill_tx(&s, slot);
    inj_session_observe_report(&s, &frag);
    assert(inj_session_phase(&s) == INJ_PHASE_SEND_BEGIN);
}

// A REJECTED for an upload that already timed out names its own, older
// generation. Taken for the upload now waiting, it aborted that one and
// counted toward the backoff.
static void test_a_late_rejection_for_an_older_upload_is_ignored(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    offer_boot_mouse(&s);
    inj_report_fragment_payload_t frag = boot_fragment();
    uint8_t slot[INJ_FRAME_SIZE];

    inj_session_observe_report(&s, &frag);
    run_upload_from(&s, 1u);  // generation 1, then its MAP_STATUS is lost
    for (uint32_t i = 0u; i < INJ_SESSION_COMMIT_TIMEOUT_SLOTS; ++i) {
        (void)inj_session_fill_tx(&s, slot);
    }
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_REPORT);

    inj_session_observe_report(&s, &frag);
    run_upload_from(&s, 6u);  // generation 2
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_COMMIT);

    const inj_map_status_payload_t late = commit_status(1u, INJ_MAP_STATUS_STATUS_REJECTED);
    inj_session_observe_map_status(&s, &late);
    assert(inj_session_phase(&s) == INJ_PHASE_WAIT_COMMIT);
    assert(s.map_rejections == 0u);

    const inj_map_status_payload_t ok = commit_status(2u, INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED);
    inj_session_observe_map_status(&s, &ok);
    assert(inj_session_phase(&s) == INJ_PHASE_INJECTING);
}

// inj_session_device_class in every phase: UNKNOWN with the link down or no
// verdict, NONE on the NO_MOUSE verdict, MOUSE / PAD once a layout is adopted.
static void test_device_class_follows_the_verdict(void)
{
    inj_session_t s;
    inj_session_init(&s);
    assert(inj_session_device_class(&s) == INJ_DEVICE_CLASS_UNKNOWN);
    inj_session_set_link(&s, true);
    assert(inj_session_device_class(&s) == INJ_DEVICE_CLASS_UNKNOWN);
    deliver(&s, 3u, 0u, NULL);
    tick(&s, INJ_SESSION_SETTLE_SLOTS);
    assert(inj_session_device_class(&s) == INJ_DEVICE_CLASS_NONE);
    assert(inj_session_no_mouse(&s));  // the wrapper still answers
    inj_session_set_link(&s, false);
    assert(inj_session_device_class(&s) == INJ_DEVICE_CLASS_UNKNOWN);
    inj_session_set_link(&s, true);
    assert(inj_session_device_class(&s) == INJ_DEVICE_CLASS_NONE);

    offer_pad(&s);  // a late pad overturns NO_MOUSE as a late mouse does
    assert(inj_session_device_class(&s) == INJ_DEVICE_CLASS_PAD);
    inj_session_observe_descriptor(&s, 4u, 0u, false);  // re-enumeration forgets it
    assert(inj_session_device_class(&s) == INJ_DEVICE_CLASS_UNKNOWN);

    inj_session_t m;
    reach_injecting(&m);
    assert(inj_session_device_class(&m) == INJ_DEVICE_CLASS_MOUSE);
}

// The forwarded reports are read back as the PC sees them -- buttons and X/Y
// running totals -- in every phase once a layout is adopted, for kmcmd's
// button ownership and pointer estimate.
static void test_forwarded_reports_are_observed(void)
{
    inj_session_t s;
    inj_session_init(&s);
    inj_session_set_link(&s, true);
    uint32_t buttons = 0u;
    int32_t x = 0;
    int32_t y = 0;
    inj_report_fragment_payload_t frag = boot_fragment();
    frag.data[0] = 0x05u;
    frag.data[1] = 3u;
    frag.data[2] = (uint8_t)-2;
    inj_session_observe_report(&s, &frag);
    assert(!inj_session_observation(&s, &buttons, &x, &y));  // no layout yet

    offer_boot_mouse(&s);
    inj_session_observe_report(&s, &frag);
    assert(inj_session_observation(&s, &buttons, &x, &y));
    assert(buttons == 0x05u && x == 3 && y == -2);

    run_upload(&s);
    inj_map_status_payload_t ok = commit_status(1u, INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED);
    inj_session_observe_map_status(&s, &ok);
    assert(inj_session_phase(&s) == INJ_PHASE_INJECTING);
    frag.data[0] = 0x00u;
    frag.data[1] = (uint8_t)-10;
    frag.data[2] = 0u;
    inj_session_observe_report(&s, &frag);
    assert(inj_session_observation(&s, &buttons, &x, &y));
    assert(buttons == 0u && x == -7 && y == -2);

    // Another generation's report is not this layout's.
    frag.descriptor_generation = 9u;
    frag.data[0] = 0x01u;
    inj_session_observe_report(&s, &frag);
    assert(inj_session_observation(&s, &buttons, &x, &y));
    assert(buttons == 0u);
}

int main(void)
{
    test_full_lifecycle();
    test_forwarded_reports_are_observed();
    test_rejection_retries_with_new_generation();
    test_repeated_rejection_backs_off_and_records_the_error();
    test_a_late_rejection_for_an_older_upload_is_ignored();
    test_release_timer_is_not_starved_by_requests();
    test_absolute_built_on_an_ended_hold_is_refused();
    test_link_drop_resumes_with_the_cached_layout();
    test_requested_relative_preempts_the_paced_drift();
    test_requested_wheel_sets_only_the_wheel_flag();
    test_second_request_is_refused_while_one_is_pending();
    test_request_is_refused_before_injecting();
    test_link_drop_discards_a_pending_request();
    test_zero_drift_emits_no_paced_relative();
    test_default_drift_is_zero();
    test_requested_buttons_emit_button_state();
    test_requested_physical_mask_emits_physical_mask();
    test_one_request_slot_is_shared_across_kinds();
    test_zero_button_mask_is_still_emitted();
    test_keyboard_only_device_becomes_no_mouse();
    test_no_verdict_while_a_completed_descriptor_is_unjudged();
    test_descriptor_traffic_restarts_the_settle_window();
    test_composite_device_targets_the_mouse_interface();
    test_a_mouse_numbered_beyond_the_slot_count_is_targeted();
    test_a_late_mouse_overturns_no_mouse();
    test_new_generation_drops_everything();
    test_report_id_mouse_is_addressed_by_its_id();
    test_report_length_override_and_conflict();
    test_wheel_on_a_wheelless_mouse_is_dropped();
    test_no_mouse_survives_a_link_bounce();
    test_no_mouse_verdict_dies_with_its_generation();
    test_reports_of_another_generation_are_ignored();
    test_a_withdrawn_descriptor_does_not_block_the_verdict();
    test_commit_timeout_retries_with_a_new_generation();
    test_button_requests_on_a_buttonless_mouse_are_dropped();
    test_pad_map_is_native_only_and_a_mouse_map_is_not();
    test_drift_is_silent_on_a_pad();
    test_relative_requests_are_refused_on_a_pad();
    test_requested_absolute_emits_absolute();
    test_absolute_drops_unmapped_channels_and_refuses_on_a_mouse();
    test_release_timer_emits_mask_zero_when_it_expires();
    test_explicit_absolute_supersedes_pending_release_timer();
    test_device_class_follows_the_verdict();

    printf("inj_session_test: ok\n");
    return 0;
}
