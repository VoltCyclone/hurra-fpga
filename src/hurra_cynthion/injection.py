"""Transactional, descriptor-generic mutation of complete native HID reports."""

# Ruff's context-manager simplification obscures nested Amaranth control-flow DSL structure.
# ruff: noqa: SIM117

from amaranth import Array, Cat, Const, Elaboratable, Module, Mux, Signal, signed
from amaranth.lib.data import ArrayLayout, StructLayout, unsigned
from amaranth.lib.memory import Memory

from .descriptors import MAX_ENDPOINT_NUMBER
from .injection_wire import (
    INJ_CLEAR_FLAG_ABSOLUTE,
    INJ_CLEAR_FLAG_BUTTONS,
    INJ_CLEAR_FLAG_MOTION,
    INJ_CLEAR_FLAG_PHYSICAL_MASKS,
    INJ_MAP_ENTRY_CHANNEL_HAT,
    INJ_MAP_ENTRY_FLAG_BUTTON,
    INJ_MAP_ENTRY_FLAG_RELATIVE,
    INJ_MAP_ENTRY_FLAG_SIGNED,
    INJ_MAP_ENTRY_FLAG_WHEEL,
    INJ_MAP_ENTRY_FLAG_X,
    INJ_MAP_ENTRY_FLAG_Y,
    INJ_RELATIVE_FLAG_PAN,
    INJ_RELATIVE_FLAG_WHEEL,
    INJ_RELATIVE_FLAG_X,
    INJ_RELATIVE_FLAG_Y,
    LIMITS,
)

__all__ = ["ReportInjectionEngine"]

STATE_LAYOUT = StructLayout(
    {
        "interface_number": unsigned(8),
        "endpoint_number": unsigned(8),
        "report_id": unsigned(8),
        "descriptor_generation": unsigned(16),
        "map_generation": unsigned(16),
        "x": signed(32),
        "y": signed(32),
        "wheel": signed(32),
        "pan": signed(32),
        "buttons": unsigned(64),
        "masks": unsigned(64),
        "sequence": unsigned(16),
        "report_length": unsigned(7),
        "click_active": unsigned(1),
        "click_release_target": unsigned(32),
        # Buttons to restore when the click times out. The click command
        # carries held | clicked, so the pre-click mask is kept here.
        "click_restore": unsigned(64),
    }
)

#: Channels an ABSOLUTE command can hold, indexed by MAP_ENTRY_CHANNEL (LX .. HAT).
ABSOLUTE_CHANNELS = INJ_MAP_ENTRY_CHANNEL_HAT + 1

# Held absolute values, one record per layout slot, in a memory of their own
# beside STATE_LAYOUT rather than widening it: that record's write enable is
# commit_allowed <- snapshot_matches <- store.active_bank, a failing cone family
# on 2 of 12 seeds, and 119 more bits of fan-out there is the wrong place.
PAD_STATE_LAYOUT = StructLayout(
    {
        "held_mask": unsigned(ABSOLUTE_CHANNELS),
        "held_values": ArrayLayout(signed(16), ABSOLUTE_CHANNELS),
    }
)


class ReportInjectionEngine(Elaboratable):
    """Buffer and transactionally mutate one complete tagged HID report.

    Field offsets use the complete report's wire coordinates. In particular,
    byte zero remains part of the template when a Report ID is present; no
    offset adjustment is made in this engine.

    Decoded command inputs use one valid/ready channel per command type. A
    command that targets a report is held pending until the complete resulting
    report is accepted. This makes ``*_ready`` a transactional acknowledgement:
    residual, button, mask, and command-sequence state all advance on the same
    final-byte handshake.
    """

    def __init__(self, map_store) -> None:
        self.map_store = map_store

        # Tagged native-report input from ReportMergeMux.
        self.report_valid = Signal()
        self.report_ready = Signal()
        self.report_data = Signal(8)
        self.report_first = Signal()
        self.report_last = Signal()
        self.report_interface = Signal(8)
        self.report_endpoint = Signal(4)
        #: The report being captured was dropped upstream before its last
        #: byte. The fragment is discarded, never completed by later bytes.
        self.report_abort = Signal()

        # Buffered report output to ReportRelay.
        self.output_valid = Signal()
        self.output_ready = Signal()
        self.output_data = Signal(8)
        self.output_first = Signal()
        self.output_last = Signal()
        self.output_interface = Signal(8)
        self.output_endpoint = Signal(4)
        self.output_report_id = Signal(8)

        # USB-time scheduling inputs. A timed click's hold is wall time: the
        # integration supplies a free-running millisecond count, derived from
        # the host's frame ticks. Counting accepted reports instead meant a
        # mouse that NAKs while idle never released a click, and a hold sized
        # for 8 reports/ms ran eight times long on a 1 kHz device.
        self.sof_tick = Signal()
        self.millisecond_count = Signal(32)

        #: Bit n: endpoint number n's interface is in boot protocol, so its
        #: reports are in the boot layout, not the one the map describes.
        #: Registered at the plane edge. Such reports pass through untouched,
        #: are never queried against the map, and get no stationary reports.
        self.boot_protocol = Signal(MAX_ENDPOINT_NUMBER + 1)

        # Decoded relative command.
        self.relative_valid = Signal()
        self.relative_ready = Signal()
        self.relative_interface = Signal(8)
        self.relative_endpoint = Signal(8)
        self.relative_report_id = Signal(8)
        self.relative_flags = Signal(4)
        self.relative_x = Signal(signed(32))
        self.relative_y = Signal(signed(32))
        self.relative_wheel = Signal(signed(32))
        self.relative_pan = Signal(signed(32))
        self.relative_command_sequence = Signal(16)

        # Decoded injected-button state command.
        self.button_valid = Signal()
        self.button_ready = Signal()
        self.button_interface = Signal(8)
        self.button_endpoint = Signal(8)
        self.button_report_id = Signal(8)
        self.button_buttons = Signal(64)
        self.button_hold_ms = Signal(16)
        self.button_command_sequence = Signal(16)

        # Decoded physical-button suppression command.
        self.mask_valid = Signal()
        self.mask_ready = Signal()
        self.mask_interface = Signal(8)
        self.mask_endpoint = Signal(8)
        self.mask_report_id = Signal(8)
        self.mask_buttons = Signal(64)
        self.mask_command_sequence = Signal(16)

        # Decoded absolute "set" command (pads: sticks, triggers, hat). While a
        # channel is held, every report of its layout carries the held value in
        # place of the physical one. The mask is the FULL held set, as
        # BUTTON_STATE's is: a clear bit releases the channel and its value is
        # ignored. Values are written masked to the field's width, never
        # clamped -- the MCU owns the logical range (a hat's null is 8 in a
        # 0..7 field).
        self.absolute_valid = Signal()
        self.absolute_ready = Signal()
        self.absolute_interface = Signal(8)
        self.absolute_endpoint = Signal(8)
        self.absolute_report_id = Signal(8)
        self.absolute_mask = Signal(ABSOLUTE_CHANNELS)
        self.absolute_values = [
            Signal(signed(16), name=f"absolute_value{k}") for k in range(ABSOLUTE_CHANNELS)
        ]
        self.absolute_command_sequence = Signal(16)

        # Decoded clear command. Clear is global and is committed with the next
        # mapped report transaction; later integration can fan it out across
        # cached layouts when stationary scheduling is added.
        self.clear_valid = Signal()
        self.clear_ready = Signal()
        self.clear_flags = Signal(16)
        self.clear_command_sequence = Signal(16)

        # Observable state for the most recently committed target.
        self.pending_x = Signal(signed(32))
        self.pending_y = Signal(signed(32))
        self.pending_wheel = Signal(signed(32))
        self.pending_pan = Signal(signed(32))
        self.injected_buttons = Signal(64)
        self.physical_mask = Signal(64)
        #: Held channels of the most recently committed transaction's layout.
        self.held_mask = Signal(ABSOLUTE_CHANNELS)
        #: One cycle per committed ABSOLUTE transaction (debug counter source).
        self.absolute_commit_pulse = Signal()
        self.last_committed_command_sequence = Signal(16)
        self.command_committed = Signal()
        self.command_overflow = Signal(32)
        #: One cycle when a full stationary scan, with every layout seeded,
        #: found no layout for the command that was offered throughout it. No
        #: transaction can ever ack such a command, so the plane drops it
        #: rather than let it hold the one-deep RX queue for good.
        self.command_unserved = Signal()

        # Simulation-visible scan instrumentation; these are combinational
        # aliases of the stationary scan FSM state and current slot.
        self._stationary_scan_active = Signal()
        self._stationary_scan_index = Signal(range(LIMITS["layouts"]))

        # Simulation-visible field-pipeline instrumentation. The metadata and
        # total signals are the actual registered stage boundaries.
        self._entry_snapshot_active = Signal()
        self._entry_dispatch_active = Signal()
        self._field_total_capture_active = Signal()
        self._field_commit_active = Signal()
        self._entry_matches_q = Signal()
        self._entry_class_q = Signal(2)
        self._entry_bit_offset_q = Signal(16)
        self._entry_bit_width_q = Signal(8)
        self._entry_usage_q = Signal(16)
        self._entry_signed_q = Signal()
        self._entry_axis_q = Signal(2)
        self._entry_channel_q = Signal(3)
        self._entry_logical_minimum_q = Signal(signed(32))
        self._entry_logical_maximum_q = Signal(signed(32))
        self._field_total_q = Signal(signed(34))

    def elaborate(self, platform) -> Module:
        del platform
        m = Module()
        store = self.map_store

        report_buffer = Memory(
            shape=16,
            depth=LIMITS["report_bytes"],
            init=[],
            attrs={"ram_style": "distributed"},
        )
        m.submodules.report_buffer = report_buffer
        report_buffer_read = report_buffer.read_port(domain="usb")
        report_buffer_write = report_buffer.write_port(domain="usb")
        buffer_read_address = Signal(range(LIMITS["report_bytes"]))
        buffer_read_enable = Signal()
        buffer_write_address = Signal(range(LIMITS["report_bytes"]))
        buffer_write_data = Signal(16)
        buffer_write_enable = Signal()
        buffer_native_byte = report_buffer_read.data[:8]
        buffer_working_byte = report_buffer_read.data[8:]

        input_index = Signal(range(64))
        output_index = Signal(range(64))
        stationary_load_index = Signal(range(64))
        # Byte address presented to the template cache. It runs one ahead of
        # ``stationary_load_index`` because the cache is now a byte-wide
        # synchronous memory: the data valid this cycle is whatever address was
        # presented last cycle.
        stationary_fetch_index = Signal(range(64))
        cache_copy_index = Signal(range(64))
        report_length = Signal(7)
        captured_first_byte = Signal(8)
        captured_interface = Signal(8)
        captured_endpoint = Signal(4)
        captured_boot = Signal()
        selected_report_id = Signal(8)
        layout_query_report_id = Signal(8)
        snapshot_descriptor_generation = Signal(16)
        snapshot_map_generation = Signal(16)
        snapshot_bank = Signal()
        snapshot_entry_count = Signal(7)

        # One canonical state record is retained at the same bounded slot as
        # its active map layout. Validity and per-category live masks stay in
        # registers so invalidation and global CLEAR remain atomic.
        layout_count = LIMITS["layouts"]
        state_valid = Signal(layout_count, name="state_valid")
        state_motion_live = Signal(layout_count, name="state_motion_live")
        state_buttons_live = Signal(layout_count, name="state_buttons_live")
        state_masks_live = Signal(layout_count, name="state_masks_live")
        state_absolute_live = Signal(layout_count, name="state_absolute_live")
        selected_state = Signal(range(layout_count))
        selected_state_available = Signal()
        stationary_prefetch_index = Signal(range(layout_count))
        stationary_scan_index = Signal(range(layout_count))
        stationary_decision_valid = Signal()
        stationary_decision_pending = Signal()
        stationary_decision_last = Signal()
        stationary_decision_index = Signal(range(layout_count))
        stationary_decision_interface = Signal(8)
        stationary_decision_endpoint = Signal(4)
        stationary_decision_report_id = Signal(8)
        stationary_decision_report_length = Signal(7)
        stationary_predicate_valid_q = Signal()
        stationary_predicate_motion_q = Signal()
        stationary_predicate_relative_q = Signal()
        stationary_predicate_button_q = Signal()
        stationary_predicate_mask_q = Signal()
        stationary_predicate_click_q = Signal()
        stationary_predicate_absolute_q = Signal()
        stationary_predicate_clear_q = Signal()
        stationary_predicate_last_q = Signal()
        stationary_predicate_index_q = Signal(range(layout_count))
        stationary_predicate_interface_q = Signal(8)
        stationary_predicate_endpoint_q = Signal(4)
        stationary_predicate_boot_q = Signal()
        stationary_predicate_report_id_q = Signal(8)
        stationary_predicate_report_length_q = Signal(7)

        state_memory = Memory(
            shape=STATE_LAYOUT,
            depth=layout_count,
            init=[],
            attrs={"ram_style": "distributed"},
        )
        m.submodules.layout_state = state_memory
        state_memory_read = state_memory.read_port(domain="usb")
        state_memory_write = state_memory.write_port(domain="usb")
        state_memory_read_address = Signal(range(layout_count))
        state_memory_write_enable = Signal()
        state_record = state_memory_read.data
        state_record_matches = (
            state_valid.bit_select(selected_state, 1)
            & (state_record.interface_number == captured_interface)
            & (state_record.endpoint_number == captured_endpoint)
            & (state_record.report_id == selected_report_id)
            & (state_record.descriptor_generation == snapshot_descriptor_generation)
            & (state_record.map_generation == snapshot_map_generation)
        )

        pad_memory = Memory(
            shape=PAD_STATE_LAYOUT,
            depth=layout_count,
            init=[],
            attrs={"ram_style": "distributed"},
        )
        m.submodules.pad_state = pad_memory
        pad_memory_read = pad_memory.read_port(domain="usb")
        pad_memory_write = pad_memory.write_port(domain="usb")
        pad_record = pad_memory_read.data
        # Written one cycle after the handshake that writes the state record,
        # from a registered enable, so the commit's own cone grows by nothing.
        # Nothing reads a pad record until the next transaction's STATE_READ_WAIT
        # (>= 4 cycles later), and the scan predicate never reads held values,
        # so the delay is invisible. (A write landing in the same cycle as the
        # scan's slot-0 read is not transparent, and that read ignores pad_record.)
        pad_write_pending = Signal()
        m.d.usb += pad_write_pending.eq(0)

        # One byte per address rather than a whole report per address.
        #
        # As 512 bits x 16 this was the single largest LUTRAM in the design:
        # ECP5 LUTRAM costs ceil(width/4) x ceil(depth/16) TRELLIS_DPR16X4, so
        # it scales with total bits and a wide-shallow shape spends hundreds of
        # LUTs. As 8 bits x 1024 it is the same 8,192 bits but lands in a single
        # 18 kb block RAM, of which only 27 of 56 were in use.
        #
        # The cost is that reads are now one byte per cycle from a synchronous
        # port, where before the whole report arrived in one read and bytes were
        # selected combinationally. ``stationary_fetch_index`` covers that by
        # running one address ahead of the byte being written.
        template_cache = Memory(
            shape=8,
            depth=layout_count * LIMITS["report_bytes"],
            init=[],
        )
        m.submodules.stationary_template_cache = template_cache
        template_cache_read = template_cache.read_port(domain="usb")
        template_cache_write = template_cache.write_port(domain="usb")
        template_cache_write_enable = Signal()
        m.d.comb += [
            # report_bytes is a power of two, so layout*64 + byte is a
            # concatenation rather than a multiply.
            template_cache_read.addr.eq(Cat(stationary_fetch_index, stationary_prefetch_index)),
            template_cache_write.addr.eq(Cat(cache_copy_index, selected_state)),
            template_cache_write.data.eq(buffer_native_byte),
            template_cache_write.en.eq(template_cache_write_enable),
        ]

        scan_record_matches = (
            store.active_valid
            & state_valid.bit_select(stationary_scan_index, 1)
            & (state_record.descriptor_generation == store.active_descriptor_generation)
            & (state_record.map_generation == store.active_generation)
        )
        scan_motion_live = state_motion_live.bit_select(stationary_scan_index, 1)
        scan_buttons_live = state_buttons_live.bit_select(stationary_scan_index, 1)
        scan_x = Mux(scan_record_matches & scan_motion_live, state_record.x, 0)
        scan_y = Mux(scan_record_matches & scan_motion_live, state_record.y, 0)
        scan_wheel = Mux(scan_record_matches & scan_motion_live, state_record.wheel, 0)
        scan_pan = Mux(scan_record_matches & scan_motion_live, state_record.pan, 0)
        scan_click_active = scan_record_matches & scan_buttons_live & state_record.click_active
        scan_release_delta = Signal(32)
        m.d.comb += scan_release_delta.eq(
            self.millisecond_count - state_record.click_release_target
        )
        scan_incoming_relative = (
            self.relative_valid
            & (self.relative_interface == state_record.interface_number)
            & (self.relative_endpoint == state_record.endpoint_number)
            & (self.relative_report_id == state_record.report_id)
        )
        # Deliberately not compared against the current state: a command that
        # changes nothing still needs a report transaction to be acked, or it
        # blocks the plane's RX queue until the device next moves. That
        # includes a zero RELATIVE: excluding it here made the scan declare it
        # unserved, and the plane dropped a command the native path would ack.
        scan_incoming_button = (
            self.button_valid
            & (self.button_interface == state_record.interface_number)
            & (self.button_endpoint == state_record.endpoint_number)
            & (self.button_report_id == state_record.report_id)
        )
        scan_incoming_mask = (
            self.mask_valid
            & (self.mask_interface == state_record.interface_number)
            & (self.mask_endpoint == state_record.endpoint_number)
            & (self.mask_report_id == state_record.report_id)
        )
        # Deliberately not compared against the held state either: a redundant
        # ABSOLUTE still needs a transaction to be acked.
        scan_incoming_absolute = (
            self.absolute_valid
            & (self.absolute_interface == state_record.interface_number)
            & (self.absolute_endpoint == state_record.endpoint_number)
            & (self.absolute_report_id == state_record.report_id)
        )
        scan_motion_pending = scan_record_matches & (
            (scan_x != 0) | (scan_y != 0) | (scan_wheel != 0) | (scan_pan != 0)
        )
        scan_relative_pending = scan_record_matches & scan_incoming_relative
        scan_button_pending = scan_record_matches & scan_incoming_button
        scan_mask_pending = scan_record_matches & scan_incoming_mask
        scan_absolute_pending = scan_record_matches & scan_incoming_absolute
        # CLEAR names no layout and commits with any mapped transaction, so the
        # first live record carries it. Without this a CLEAR to a still device
        # waited for the next native report with the RX queue blocked behind it.
        scan_clear_pending = scan_record_matches & self.clear_valid
        scan_click_pending = scan_click_active & ~scan_release_delta[-1]

        relative_targets_report = (
            self.relative_valid
            & (self.relative_interface == captured_interface)
            & (self.relative_endpoint == captured_endpoint)
            & (self.relative_report_id == selected_report_id)
        )
        button_targets_report = (
            self.button_valid
            & (self.button_interface == captured_interface)
            & (self.button_endpoint == captured_endpoint)
            & (self.button_report_id == selected_report_id)
        )
        mask_targets_report = (
            self.mask_valid
            & (self.mask_interface == captured_interface)
            & (self.mask_endpoint == captured_endpoint)
            & (self.mask_report_id == selected_report_id)
        )
        absolute_targets_report = (
            self.absolute_valid
            & (self.absolute_interface == captured_interface)
            & (self.absolute_endpoint == captured_endpoint)
            & (self.absolute_report_id == selected_report_id)
        )

        working_x = Signal(signed(32))
        working_y = Signal(signed(32))
        working_wheel = Signal(signed(32))
        working_pan = Signal(signed(32))
        working_buttons = Signal(64)
        working_mask = Signal(64)
        captured_raw_x = Signal(signed(32))
        captured_raw_y = Signal(signed(32))
        captured_raw_wheel = Signal(signed(32))
        captured_raw_pan = Signal(signed(32))
        captured_raw_buttons = Signal(64)
        captured_raw_mask = Signal(64)
        captured_raw_sequence = Signal(16)
        captured_raw_click_active = Signal()
        captured_raw_click_release_target = Signal(32)
        captured_raw_click_restore = Signal(64)
        working_held_mask = Signal(ABSOLUTE_CHANNELS)
        working_held_values = [
            Signal(signed(16), name=f"working_held_value{k}") for k in range(ABSOLUTE_CHANNELS)
        ]
        captured_raw_held_mask = Signal(ABSOLUTE_CHANNELS)
        captured_raw_held_values = [
            Signal(signed(16), name=f"captured_raw_held_value{k}") for k in range(ABSOLUTE_CHANNELS)
        ]
        transaction_relative = Signal()
        transaction_button = Signal()
        transaction_mask = Signal()
        transaction_clear = Signal()
        transaction_absolute = Signal()
        # A NATIVE_ONLY layout's stationary transaction: committed and acked
        # through the final-byte handshake like any other, with output_valid
        # held low so nothing reaches the relay. Registered in STATIONARY_SCAN
        # from the store's plain active_native_only register.
        transaction_suppressed = Signal()
        transaction_relative_admitted = Signal()
        transaction_relative_overflow = Signal()
        transaction_click_release = Signal()
        transaction_stationary = Signal()
        transaction_mapped = Signal()
        transaction_invalidated = Signal()
        transaction_sequence = Signal(16)
        # command_overflow counts a cycle after the commit that overflowed. It
        # is a diagnostic, and its 32-bit clock enable, driven straight off the
        # live commit_allowed (and so off the map store's bank select), was the
        # critical path on 5 of 12 seeds.
        overflow_committed = Signal()
        m.d.usb += overflow_committed.eq(0)
        output_started = Signal()
        emit_native = Signal()
        deferred_sof = Signal()
        # A scan for an offered command, as distinct from a frame's scan. It
        # only stops at slots the command targets: residual motion and click
        # releases are paced once per SOF, and a slot with work that never
        # drains (a residual on an axis no field carries) would otherwise win
        # every command scan, flooding reports and withholding the verdict.
        command_scan_due = Signal()
        scan_periodic = Signal()
        state_write_click_release_target = Signal(32)
        state_write_click_restore = Signal(64)

        # A command is only acked through a report transaction, and a
        # stationary one needs the layout's state record and template. Before
        # a native report has created them, a command for a still device
        # could not be acked, and the plane's one-deep RX queue blocked behind
        # it. Each newly active map therefore seeds every layout it declares
        # with a zero record and template (byte 0 = report ID), one layout per
        # pass through CAPTURE so native reports are held for one fill at most.
        seed_pending = Signal()
        seed_index = Signal(5)
        # An activation is only noted here and taken up in CAPTURE. Resetting
        # the cursor on the activation edge itself let a seed already in
        # SEED_CHECK or SEED_FILL write the old bank's layout into the new
        # map's slot, or step the fresh cursor past layout 0.
        seed_restart = Signal()
        m.d.comb += store.directory_index.eq(seed_index[:4])

        any_command_valid = (
            self.relative_valid
            | self.button_valid
            | self.mask_valid
            | self.absolute_valid
            | self.clear_valid
        )
        # The offered command has had a scan started for it. A command that
        # has not is scanned for at once: waiting for the next SOF held it in
        # the plane's one-deep RX queue for up to a frame, and the SPI link
        # drops whatever arrives behind a full queue.
        command_scanned = Signal()
        # Set on entry to a scan and cleared if the offer drops during it, so
        # at the end it means "one command was on offer for the whole pass".
        scan_command_held = Signal()
        m.d.usb += self.command_unserved.eq(0)

        captured_state_matches = transaction_relative
        captured_motion_live = transaction_button
        captured_buttons_live = transaction_mask
        captured_masks_live = transaction_clear
        captured_absolute_live = transaction_absolute
        captured_x = Mux(captured_state_matches & captured_motion_live, captured_raw_x, 0)
        captured_y = Mux(captured_state_matches & captured_motion_live, captured_raw_y, 0)
        captured_wheel = Mux(
            captured_state_matches & captured_motion_live,
            captured_raw_wheel,
            0,
        )
        captured_pan = Mux(captured_state_matches & captured_motion_live, captured_raw_pan, 0)
        captured_buttons = Mux(
            captured_state_matches & captured_buttons_live,
            captured_raw_buttons,
            0,
        )
        captured_mask = Mux(
            captured_state_matches & captured_masks_live,
            captured_raw_mask,
            0,
        )
        captured_held_mask = Mux(
            captured_state_matches & captured_absolute_live,
            captured_raw_held_mask,
            0,
        )
        captured_sequence = Mux(captured_state_matches, captured_raw_sequence, 0)
        captured_click_active = (
            captured_state_matches & captured_buttons_live & captured_raw_click_active
        )
        captured_click_release_target = Mux(
            captured_state_matches & captured_buttons_live,
            captured_raw_click_release_target,
            0,
        )
        captured_click_restore = Mux(
            captured_state_matches & captured_buttons_live,
            captured_raw_click_restore,
            0,
        )

        # The command decisions PREPARE builds a transaction from, registered
        # one state earlier in BASE_CAPTURE. Taken live, each ran from the
        # plane's RX staging (rx_staged_type -> *_valid -> three address
        # compares -> command mask -> the 33-bit candidate adder -> overflow
        # select) into working_* -- the critical path on 5 of 12 seeds. The
        # plane holds a command until its *_ready, and every *_ready is tied to
        # the transaction_* flags registered from these same decisions, so a
        # command that arrives between the two states simply waits for the next
        # report, exactly as one arriving a cycle after PREPARE always did.
        relative_targets_q = Signal()
        relative_flags_q = Signal.like(self.relative_flags)
        button_targets_q = Signal()
        mask_targets_q = Signal()
        clear_valid_q = Signal()
        clear_flags_q = Signal.like(self.clear_flags)
        command_x_q = Signal.like(self.relative_x)
        command_y_q = Signal.like(self.relative_y)
        command_wheel_q = Signal.like(self.relative_wheel)
        command_pan_q = Signal.like(self.relative_pan)
        absolute_targets_q = Signal()
        absolute_mask_q = Signal.like(self.absolute_mask)
        absolute_values_q = [
            Signal(signed(16), name=f"absolute_value_q{k}") for k in range(ABSOLUTE_CHANNELS)
        ]

        clear_motion = clear_valid_q & ((clear_flags_q & INJ_CLEAR_FLAG_MOTION) != 0)
        clear_buttons = clear_valid_q & ((clear_flags_q & INJ_CLEAR_FLAG_BUTTONS) != 0)
        clear_masks = clear_valid_q & ((clear_flags_q & INJ_CLEAR_FLAG_PHYSICAL_MASKS) != 0)
        clear_absolute = clear_valid_q & ((clear_flags_q & INJ_CLEAR_FLAG_ABSOLUTE) != 0)

        command_x = Mux(
            relative_targets_report & ((self.relative_flags & INJ_RELATIVE_FLAG_X) != 0),
            self.relative_x,
            0,
        )
        command_y = Mux(
            relative_targets_report & ((self.relative_flags & INJ_RELATIVE_FLAG_Y) != 0),
            self.relative_y,
            0,
        )
        command_wheel = Mux(
            relative_targets_report & ((self.relative_flags & INJ_RELATIVE_FLAG_WHEEL) != 0),
            self.relative_wheel,
            0,
        )
        command_pan = Mux(
            relative_targets_report & ((self.relative_flags & INJ_RELATIVE_FLAG_PAN) != 0),
            self.relative_pan,
            0,
        )

        captured_click_release_delta = Signal(32)
        captured_click_release_due = Signal()
        m.d.comb += [
            captured_click_release_delta.eq(self.millisecond_count - captured_click_release_target),
            captured_click_release_due.eq(
                captured_click_active & ~captured_click_release_delta[-1]
            ),
        ]
        candidate_x = Signal(signed(33))
        candidate_y = Signal(signed(33))
        candidate_wheel = Signal(signed(33))
        candidate_pan = Signal(signed(33))
        candidate_buttons = Signal(64)
        candidate_mask = Signal(64)
        minimum_residual = Const(-(1 << 31), signed(33))
        maximum_residual = Const((1 << 31) - 1, signed(33))
        m.d.comb += [
            candidate_x.eq(Mux(clear_motion, command_x_q, captured_x + command_x_q)),
            candidate_y.eq(Mux(clear_motion, command_y_q, captured_y + command_y_q)),
            candidate_wheel.eq(
                Mux(clear_motion, command_wheel_q, captured_wheel + command_wheel_q)
            ),
            candidate_pan.eq(Mux(clear_motion, command_pan_q, captured_pan + command_pan_q)),
            candidate_buttons.eq(
                Mux(
                    clear_buttons,
                    Mux(button_targets_q, self.button_buttons, 0),
                    Mux(
                        button_targets_q,
                        self.button_buttons,
                        Mux(captured_click_release_due, captured_click_restore, captured_buttons),
                    ),
                )
            ),
            candidate_mask.eq(
                Mux(
                    clear_masks,
                    Mux(mask_targets_q, self.mask_buttons, 0),
                    Mux(mask_targets_q, self.mask_buttons, captured_mask),
                )
            ),
        ]
        # The command replaces the whole held set; a clear releases it; else the
        # record's set carries. Mirrors candidate_buttons, command over clear.
        candidate_held_mask = Signal(ABSOLUTE_CHANNELS)
        candidate_held_values = [
            Signal(signed(16), name=f"candidate_held_value{k}") for k in range(ABSOLUTE_CHANNELS)
        ]
        m.d.comb += candidate_held_mask.eq(
            Mux(absolute_targets_q, absolute_mask_q, Mux(clear_absolute, 0, captured_held_mask))
        )
        for channel in range(ABSOLUTE_CHANNELS):
            m.d.comb += candidate_held_values[channel].eq(
                Mux(
                    absolute_targets_q,
                    absolute_values_q[channel],
                    captured_raw_held_values[channel],
                )
            )
        relative_overflow = relative_targets_q & (
            (
                ((relative_flags_q & INJ_RELATIVE_FLAG_X) != 0)
                & ((candidate_x < minimum_residual) | (candidate_x > maximum_residual))
            )
            | (
                ((relative_flags_q & INJ_RELATIVE_FLAG_Y) != 0)
                & ((candidate_y < minimum_residual) | (candidate_y > maximum_residual))
            )
            | (
                ((relative_flags_q & INJ_RELATIVE_FLAG_WHEEL) != 0)
                & ((candidate_wheel < minimum_residual) | (candidate_wheel > maximum_residual))
            )
            | (
                ((relative_flags_q & INJ_RELATIVE_FLAG_PAN) != 0)
                & ((candidate_pan < minimum_residual) | (candidate_pan > maximum_residual))
            )
        )
        relative_admitted = relative_targets_q & ~relative_overflow

        state_write_click_active = Signal()
        selected_state_mask = Const(1, layout_count) << selected_state
        m.d.comb += [
            state_write_click_active.eq(transaction_click_release),
            state_memory_read.addr.eq(state_memory_read_address),
            state_memory_write.addr.eq(selected_state),
            state_memory_write.en.eq(state_memory_write_enable),
            state_memory_write.data.interface_number.eq(captured_interface),
            state_memory_write.data.endpoint_number.eq(captured_endpoint),
            state_memory_write.data.report_id.eq(selected_report_id),
            state_memory_write.data.descriptor_generation.eq(snapshot_descriptor_generation),
            state_memory_write.data.map_generation.eq(snapshot_map_generation),
            state_memory_write.data.x.eq(working_x),
            state_memory_write.data.y.eq(working_y),
            state_memory_write.data.wheel.eq(working_wheel),
            state_memory_write.data.pan.eq(working_pan),
            state_memory_write.data.buttons.eq(working_buttons),
            state_memory_write.data.masks.eq(working_mask),
            state_memory_write.data.sequence.eq(transaction_sequence),
            state_memory_write.data.report_length.eq(report_length),
            state_memory_write.data.click_active.eq(state_write_click_active),
            state_memory_write.data.click_release_target.eq(state_write_click_release_target),
            state_memory_write.data.click_restore.eq(state_write_click_restore),
        ]
        m.d.comb += [
            # Same address as the state record: read beside it in STATE_READ_WAIT.
            pad_memory_read.addr.eq(state_memory_read_address),
            pad_memory_write.addr.eq(selected_state),
            pad_memory_write.en.eq(pad_write_pending),
            pad_memory_write.data.held_mask.eq(working_held_mask),
        ]
        for channel in range(ABSOLUTE_CHANNELS):
            m.d.comb += pad_memory_write.data.held_values[channel].eq(working_held_values[channel])

        entry_index = Signal(range(LIMITS["fields"]))
        bit_index = Signal(range(33))
        raw_field = Signal(32)
        emitted_field = Signal(signed(32))
        pending_buffer_address = Signal(range(LIMITS["report_bytes"]))
        pending_buffer_word = Signal(16)

        entry = store.lookup_entry
        entry_matches_q = self._entry_matches_q
        entry_class_q = self._entry_class_q
        entry_bit_offset_q = self._entry_bit_offset_q
        entry_bit_width_q = self._entry_bit_width_q
        entry_usage_q = self._entry_usage_q
        entry_signed_q = self._entry_signed_q
        entry_axis_q = self._entry_axis_q
        entry_channel_q = self._entry_channel_q
        entry_logical_minimum_q = self._entry_logical_minimum_q
        entry_logical_maximum_q = self._entry_logical_maximum_q
        field_total_q = self._field_total_q

        entry_snapshot_matches = (
            store.lookup_valid
            & (entry.interface_number == captured_interface)
            & (entry.endpoint_number == captured_endpoint)
            & (entry.report_id == selected_report_id)
            & (entry.report_length == report_length)
        )
        entry_snapshot_is_button = (entry.flags & INJ_MAP_ENTRY_FLAG_BUTTON) != 0
        entry_snapshot_is_relative = (entry.flags & INJ_MAP_ENTRY_FLAG_RELATIVE) != 0
        # 1 button, 2 relative, 3 absolute (neither flag; the store admits
        # nothing else, so there is no "none").
        entry_snapshot_class = Mux(
            entry_snapshot_is_button,
            1,
            Mux(entry_snapshot_is_relative, 2, 3),
        )
        entry_snapshot_axis = Mux(
            (entry.flags & INJ_MAP_ENTRY_FLAG_X) != 0,
            0,
            Mux(
                (entry.flags & INJ_MAP_ENTRY_FLAG_Y) != 0,
                1,
                Mux((entry.flags & INJ_MAP_ENTRY_FLAG_WHEEL) != 0, 2, 3),
            ),
        )

        absolute_bit = entry_bit_offset_q + bit_index
        template_bit = buffer_native_byte.bit_select(absolute_bit[:3], 1)

        entry_sign_index = (entry_bit_width_q - 1).as_unsigned()
        entry_sign_bit = raw_field.bit_select(entry_sign_index, 1)
        physical_wide = Signal(signed(34))
        axis_injection = Signal(signed(32))
        total_wide = Signal(signed(34))
        minimum_wide = Signal(signed(34))
        maximum_wide = Signal(signed(34))
        clamped_wide = Signal(signed(34))
        residual_wide = Signal(signed(34))
        m.d.comb += [
            physical_wide.eq(
                Mux(
                    transaction_stationary,
                    0,
                    Mux(
                        entry_signed_q,
                        Mux(
                            entry_sign_bit,
                            raw_field - (Const(1, 34) << entry_bit_width_q),
                            raw_field,
                        ),
                        raw_field,
                    ),
                )
            ),
            axis_injection.eq(
                Mux(
                    entry_axis_q == 0,
                    working_x,
                    Mux(
                        entry_axis_q == 1,
                        working_y,
                        Mux(
                            entry_axis_q == 2,
                            working_wheel,
                            working_pan,
                        ),
                    ),
                )
            ),
            total_wide.eq(physical_wide + axis_injection),
            minimum_wide.eq(entry_logical_minimum_q),
            maximum_wide.eq(entry_logical_maximum_q),
            clamped_wide.eq(
                Mux(
                    field_total_q < minimum_wide,
                    minimum_wide,
                    Mux(
                        field_total_q > maximum_wide,
                        maximum_wide,
                        field_total_q,
                    ),
                )
            ),
            residual_wide.eq(field_total_q - clamped_wide),
        ]

        # The held value an absolute entry writes. Sign-extended into the
        # 32-bit emitted_field; insertion writes exactly bit_width (<= 16) bits.
        held_value_selected = Array(working_held_values)[entry_channel_q]
        entry_channel_held = working_held_mask.bit_select(entry_channel_q, 1)

        button_usage_index = (entry_usage_q + bit_index - 1).as_unsigned()
        physical_button = template_bit
        injected_button = working_buttons.bit_select(button_usage_index, 1)
        masked_button = working_mask.bit_select(button_usage_index, 1)
        merged_button = (physical_button & ~masked_button) | injected_button
        field_bit_mask = Const(1, 8) << absolute_bit[:3]
        inserted_working_byte = Mux(
            emitted_field.bit_select(bit_index, 1),
            buffer_working_byte | field_bit_mask,
            buffer_working_byte & ~field_bit_mask,
        )
        merged_working_byte = Mux(
            merged_button,
            buffer_working_byte | field_bit_mask,
            buffer_working_byte & ~field_bit_mask,
        )

        snapshot_matches = (
            store.active_valid
            & (store.active_descriptor_generation == snapshot_descriptor_generation)
            & (store.active_generation == snapshot_map_generation)
            & (store.active_bank == snapshot_bank)
        )

        m.d.comb += [
            store.layout_interface.eq(captured_interface),
            store.layout_endpoint.eq(captured_endpoint),
            store.layout_report_id.eq(layout_query_report_id),
            store.query_valid.eq(0),
            store.lookup_index.eq(entry_index),
            self.report_ready.eq(0),
            self.output_valid.eq(0),
            self.output_data.eq(Mux(emit_native, buffer_native_byte, buffer_working_byte)),
            self.output_first.eq(output_index == 0),
            self.output_last.eq(output_index == report_length - 1),
            self.output_interface.eq(captured_interface),
            self.output_endpoint.eq(captured_endpoint),
            self.output_report_id.eq(Mux(transaction_mapped, selected_report_id, 0)),
            self.relative_ready.eq(0),
            self.button_ready.eq(0),
            self.mask_ready.eq(0),
            self.clear_ready.eq(0),
            self.absolute_ready.eq(0),
            template_cache_write_enable.eq(0),
            state_memory_read_address.eq(selected_state),
            state_memory_write_enable.eq(0),
            self._stationary_scan_active.eq(0),
            self._stationary_scan_index.eq(stationary_scan_index),
            self._entry_snapshot_active.eq(0),
            self._entry_dispatch_active.eq(0),
            self._field_total_capture_active.eq(0),
            self._field_commit_active.eq(0),
            buffer_read_address.eq(0),
            buffer_read_enable.eq(0),
            buffer_write_address.eq(0),
            buffer_write_data.eq(0),
            buffer_write_enable.eq(0),
            report_buffer_read.addr.eq(buffer_read_address),
            report_buffer_read.en.eq(buffer_read_enable),
            report_buffer_write.addr.eq(buffer_write_address),
            report_buffer_write.data.eq(buffer_write_data),
            report_buffer_write.en.eq(buffer_write_enable),
        ]

        m.d.usb += self.command_committed.eq(0)
        m.d.usb += self.absolute_commit_pulse.eq(0)

        # An SOF the FSM is too busy to start a scan for waits for the next
        # one: a command's scan, or a report's, can be under way at any point
        # in a frame. CAPTURE clears it when it starts the scan.
        with m.If(self.sof_tick):
            m.d.usb += deferred_sof.eq(1)

        # Ahead of the FSM, whose own assignments to these take precedence.
        with m.If(~any_command_valid | self.command_unserved):
            m.d.usb += command_scanned.eq(0)
        with m.Elif(~command_scanned):
            m.d.usb += command_scan_due.eq(1)

        def start_report() -> None:
            # Takes a report's first byte, wherever capture stands: it starts
            # the buffer over at offset zero and latches this report's tags.
            m.d.comb += [
                buffer_write_address.eq(0),
                buffer_write_data.eq(Cat(self.report_data, self.report_data)),
                buffer_write_enable.eq(1),
            ]
            m.d.usb += [
                input_index.eq(0),
                captured_first_byte.eq(self.report_data),
                captured_interface.eq(self.report_interface),
                captured_endpoint.eq(self.report_endpoint),
                # Latched once per report, so one in flight as the
                # device changes protocol is wholly one or the other.
                captured_boot.eq((self.boot_protocol >> self.report_endpoint)[0]),
                transaction_stationary.eq(0),
                transaction_suppressed.eq(0),
            ]
            with m.If(self.report_last):
                m.d.usb += [
                    report_length.eq(1),
                    layout_query_report_id.eq(self.report_data),
                ]
                m.next = "QUERY_REPORT_ID_ISSUE"
            with m.Else():
                m.next = "CAPTURE_REST"

        with m.FSM(domain="usb"):
            with m.State("CAPTURE"):
                m.d.comb += self.report_ready.eq(self.report_valid & self.report_first)
                with m.If(self.report_valid & self.report_first):
                    start_report()
                with m.Elif(
                    (self.sof_tick | deferred_sof | command_scan_due)
                    & store.active_valid
                    & (state_valid != 0)
                    # A zero-layout map has nothing to scan, and the scan's
                    # termination depends on there being at least one slot.
                    & (store.active_layout_count != 0)
                ):
                    m.d.comb += state_memory_read_address.eq(0)
                    m.d.usb += [
                        deferred_sof.eq(0),
                        command_scan_due.eq(0),
                        scan_periodic.eq(self.sof_tick | deferred_sof),
                        scan_command_held.eq(any_command_valid),
                        command_scanned.eq(any_command_valid),
                        stationary_scan_index.eq(0),
                        stationary_predicate_valid_q.eq(0),
                        stationary_decision_valid.eq(0),
                        snapshot_descriptor_generation.eq(store.active_descriptor_generation),
                        snapshot_map_generation.eq(store.active_generation),
                        snapshot_bank.eq(store.active_bank),
                        snapshot_entry_count.eq(store.active_entry_count),
                    ]
                    m.next = "STATIONARY_SCAN"
                with m.Elif(
                    any_command_valid
                    & ~self.command_unserved
                    & store.active_valid
                    & (store.active_layout_count == 0)
                    & ~seed_restart
                    & ~store.activated
                ):
                    # A zero-layout map is never scanned, so nothing else
                    # would give its commands a verdict, and one would sit in
                    # the plane's RX queue until the session dropped. The
                    # guard on the pulse keeps one command from taking two.
                    m.d.usb += self.command_unserved.eq(1)
                with m.Elif(seed_restart):
                    m.d.usb += [
                        seed_restart.eq(0),
                        seed_pending.eq(1),
                        seed_index.eq(0),
                    ]
                with m.Elif(seed_pending):
                    with m.If(~store.active_valid | (seed_index >= store.active_layout_count)):
                        # One more scan with the walk finished, so a command
                        # no layout carries gets its verdict now.
                        m.d.usb += [seed_pending.eq(0), command_scan_due.eq(1)]
                    with m.Else():
                        m.d.comb += state_memory_read_address.eq(seed_index[:4])
                        m.next = "SEED_CHECK"

            with m.State("SEED_CHECK"):
                # A record a native report has already committed against this
                # map is kept. Either way the layout is scanned on the next
                # CAPTURE, so a command waiting on it is served at once rather
                # than on the next frame.
                seed_record_current = (
                    state_valid.bit_select(seed_index[:4], 1)
                    & (state_record.descriptor_generation == store.active_descriptor_generation)
                    & (state_record.map_generation == store.active_generation)
                )
                m.d.usb += deferred_sof.eq(1)
                with m.If(seed_restart | store.activated):
                    # The bank flipped under this read: the directory entry and
                    # the generations no longer belong to one map. Start over.
                    m.next = "CAPTURE"
                with m.Elif(seed_record_current):
                    m.d.usb += seed_index.eq(seed_index + 1)
                    m.next = "CAPTURE"
                with m.Else():
                    m.d.usb += [
                        selected_state.eq(seed_index[:4]),
                        captured_interface.eq(store.directory.interface_number),
                        captured_endpoint.eq(store.directory.endpoint_number[:4]),
                        selected_report_id.eq(store.directory.report_id),
                        report_length.eq(store.directory.report_length),
                        snapshot_descriptor_generation.eq(store.active_descriptor_generation),
                        snapshot_map_generation.eq(store.active_generation),
                        working_x.eq(0),
                        working_y.eq(0),
                        working_wheel.eq(0),
                        working_pan.eq(0),
                        working_buttons.eq(0),
                        working_mask.eq(0),
                        working_held_mask.eq(0),
                        *[value.eq(0) for value in working_held_values],
                        transaction_sequence.eq(0),
                        transaction_click_release.eq(0),
                        state_write_click_release_target.eq(0),
                        state_write_click_restore.eq(0),
                        stationary_load_index.eq(0),
                    ]
                    m.next = "SEED_FILL"

            with m.State("SEED_FILL"):
                # Through the report buffer, so CACHE_COPY caches it like a
                # native template. The record is written with the last byte.
                seed_byte = Mux(stationary_load_index == 0, selected_report_id, 0)
                m.d.comb += [
                    buffer_write_address.eq(stationary_load_index),
                    buffer_write_data.eq(Cat(seed_byte, seed_byte)),
                    buffer_write_enable.eq(1),
                ]
                with m.If(stationary_load_index == report_length - 1):
                    m.d.comb += state_memory_write_enable.eq(1)
                    m.d.usb += [
                        state_valid.eq(state_valid | selected_state_mask),
                        state_motion_live.eq(state_motion_live | selected_state_mask),
                        state_buttons_live.eq(state_buttons_live | selected_state_mask),
                        state_masks_live.eq(state_masks_live | selected_state_mask),
                        state_absolute_live.eq(state_absolute_live | selected_state_mask),
                        # The pad record follows a cycle later, released.
                        pad_write_pending.eq(1),
                        seed_index.eq(seed_index + 1),
                        cache_copy_index.eq(0),
                    ]
                    m.next = "CACHE_COPY_PRIME"
                with m.Else():
                    m.d.usb += stationary_load_index.eq(stationary_load_index + 1)

            with m.State("STATIONARY_SCAN"):
                # A zero-layout active map has no slot index that can equal
                # active_layout_count - 1, so the scan must terminate explicitly.
                # (active_layout_count is unsigned(5), so the subtraction widens to
                # signed(6) and the comparison against unsigned(4) is never true.)
                scan_last = (store.active_layout_count == 0) | (
                    stationary_scan_index == store.active_layout_count - 1
                )
                scan_next = Mux(scan_last, 0, stationary_scan_index + 1)
                m.d.comb += [
                    self._stationary_scan_active.eq(1),
                    state_memory_read_address.eq(scan_next),
                ]
                m.d.usb += [
                    stationary_scan_index.eq(scan_next),
                    stationary_predicate_valid_q.eq(1),
                    # Residuals ride native reports on a NATIVE_ONLY layout; every
                    # command kind still acks.
                    stationary_predicate_motion_q.eq(
                        scan_motion_pending & ~store.active_native_only & scan_periodic
                    ),
                    stationary_predicate_relative_q.eq(scan_relative_pending),
                    stationary_predicate_button_q.eq(scan_button_pending),
                    stationary_predicate_mask_q.eq(scan_mask_pending),
                    stationary_predicate_click_q.eq(scan_click_pending & scan_periodic),
                    stationary_predicate_absolute_q.eq(scan_absolute_pending),
                    stationary_predicate_clear_q.eq(scan_clear_pending),
                    stationary_predicate_last_q.eq(scan_last),
                    stationary_predicate_index_q.eq(stationary_scan_index),
                    stationary_predicate_interface_q.eq(state_record.interface_number),
                    stationary_predicate_endpoint_q.eq(state_record.endpoint_number),
                    # The record's number is a map entry's u8; only 1..15
                    # can name a captured endpoint.
                    stationary_predicate_boot_q.eq(
                        (self.boot_protocol >> state_record.endpoint_number[:4])[0]
                        & (state_record.endpoint_number[4:] == 0)
                    ),
                    stationary_predicate_report_id_q.eq(state_record.report_id),
                    stationary_predicate_report_length_q.eq(state_record.report_length),
                    stationary_decision_valid.eq(stationary_predicate_valid_q),
                    stationary_decision_pending.eq(
                        (
                            stationary_predicate_motion_q
                            | stationary_predicate_relative_q
                            | stationary_predicate_button_q
                            | stationary_predicate_mask_q
                            | stationary_predicate_click_q
                            | stationary_predicate_absolute_q
                            | stationary_predicate_clear_q
                        )
                        # A report-layout template must not be synthesised
                        # onto an endpoint sending boot-layout reports.
                        & ~stationary_predicate_boot_q
                    ),
                    stationary_decision_last.eq(stationary_predicate_last_q),
                    stationary_decision_index.eq(stationary_predicate_index_q),
                    stationary_decision_interface.eq(stationary_predicate_interface_q),
                    stationary_decision_endpoint.eq(stationary_predicate_endpoint_q),
                    stationary_decision_report_id.eq(stationary_predicate_report_id_q),
                    stationary_decision_report_length.eq(stationary_predicate_report_length_q),
                ]
                with m.If(~snapshot_matches):
                    m.next = "CAPTURE"
                with m.Elif(stationary_decision_valid & stationary_decision_pending):
                    m.d.usb += [
                        stationary_prefetch_index.eq(stationary_decision_index),
                        selected_state.eq(stationary_decision_index),
                        selected_state_available.eq(1),
                        captured_interface.eq(stationary_decision_interface),
                        captured_endpoint.eq(stationary_decision_endpoint),
                        selected_report_id.eq(stationary_decision_report_id),
                        layout_query_report_id.eq(stationary_decision_report_id),
                        report_length.eq(stationary_decision_report_length),
                        transaction_mapped.eq(1),
                        transaction_stationary.eq(1),
                        transaction_suppressed.eq(store.active_native_only),
                        stationary_load_index.eq(0),
                        stationary_fetch_index.eq(0),
                    ]
                    m.next = "STATIONARY_PREFETCH"
                with m.Elif(stationary_decision_valid & stationary_decision_last):
                    # Every seeded layout was offered this command and none
                    # took it. While a seed is outstanding its layout may still
                    # be the one, so the verdict waits for the walk to finish.
                    m.d.usb += self.command_unserved.eq(
                        scan_command_held
                        & any_command_valid
                        & ~seed_pending
                        & ~seed_restart
                        & ~store.activated
                    )
                    m.next = "CAPTURE"
                with m.Else():
                    m.d.usb += scan_command_held.eq(scan_command_held & any_command_valid)
                    m.next = "STATIONARY_SCAN"

            with m.State("STATIONARY_PREFETCH"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    # Byte 0's address was presented on entry to this state, so
                    # its data lands with the first LOAD cycle. Step the address
                    # on so LOAD always has the next byte in flight.
                    m.d.usb += stationary_fetch_index.eq(1)
                    m.next = "STATIONARY_LOAD"

            with m.State("STATIONARY_LOAD"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    cached_byte = template_cache_read.data
                    m.d.comb += [
                        buffer_write_address.eq(stationary_load_index),
                        buffer_write_data.eq(Cat(cached_byte, cached_byte)),
                        buffer_write_enable.eq(1),
                    ]
                    with m.If(stationary_load_index == report_length - 1):
                        m.next = "BASE_CAPTURE"
                    with m.Else():
                        m.d.usb += [
                            stationary_load_index.eq(stationary_load_index + 1),
                            stationary_fetch_index.eq(stationary_fetch_index + 1),
                        ]

            # A capture only ever completes with bytes of the report it
            # started on. The merge drops a report on a disconnect or a polling
            # failure, and the next byte it offers starts another report --
            # possibly the next TARGET session's. Taken as a continuation, that
            # report's bytes reached the PC behind the old one's, under the old
            # one's endpoint tag and report ID. So an abort discards the
            # fragment; a first byte restarts capture whether or not an abort
            # was seen; and a report longer than the buffer is drained and
            # dropped, where the index used to wrap over its first bytes.
            with m.State("CAPTURE_REST"):
                m.d.comb += self.report_ready.eq(1)
                with m.If(self.report_abort):
                    m.next = "CAPTURE"
                with m.Elif(self.report_valid & self.report_first):
                    start_report()
                with m.Elif(self.report_valid & (input_index == LIMITS["report_bytes"] - 1)):
                    with m.If(~self.report_last):
                        m.next = "CAPTURE_DISCARD"
                    with m.Else():
                        m.next = "CAPTURE"
                with m.Elif(self.report_valid):
                    m.d.comb += [
                        buffer_write_address.eq(input_index + 1),
                        buffer_write_data.eq(Cat(self.report_data, self.report_data)),
                        buffer_write_enable.eq(1),
                    ]
                    m.d.usb += [
                        input_index.eq(input_index + 1),
                    ]
                    with m.If(self.report_last):
                        m.d.usb += [
                            report_length.eq(input_index + 2),
                            layout_query_report_id.eq(captured_first_byte),
                        ]
                        m.next = "QUERY_REPORT_ID_ISSUE"

            # The rest of an oversized report, taken and dropped so the source
            # is not left waiting on a consumer that will never accept it.
            with m.State("CAPTURE_DISCARD"):
                m.d.comb += self.report_ready.eq(1)
                with m.If(self.report_abort):
                    m.next = "CAPTURE"
                with m.Elif(self.report_valid & self.report_first):
                    start_report()
                with m.Elif(self.report_valid & self.report_last):
                    m.next = "CAPTURE"

            with m.State("QUERY_REPORT_ID_ISSUE"):
                with m.If(captured_boot):
                    # Passed through native, without ever querying the map:
                    # nothing in it describes the boot layout.
                    m.d.usb += [
                        output_index.eq(0),
                        output_started.eq(0),
                        emit_native.eq(1),
                        transaction_mapped.eq(0),
                        selected_state_available.eq(0),
                    ]
                    m.next = "OUTPUT_PRIME"
                with m.Else():
                    m.d.comb += store.query_valid.eq(1)
                    with m.If(store.query_ready):
                        m.d.usb += [
                            snapshot_descriptor_generation.eq(store.active_descriptor_generation),
                            snapshot_map_generation.eq(store.active_generation),
                            snapshot_bank.eq(store.active_bank),
                            snapshot_entry_count.eq(store.active_entry_count),
                        ]
                        m.next = "QUERY_REPORT_ID_WAIT"

            with m.State("QUERY_REPORT_ID_WAIT"):
                with m.If(~snapshot_matches):
                    m.d.usb += [
                        output_index.eq(0),
                        output_started.eq(0),
                        emit_native.eq(1),
                        transaction_mapped.eq(0),
                        selected_state_available.eq(0),
                    ]
                    m.next = "OUTPUT_PRIME"
                with m.Elif(store.result_valid):
                    with m.If(store.layout_found & (store.layout_report_length == report_length)):
                        m.d.usb += [
                            selected_report_id.eq(layout_query_report_id),
                            selected_state.eq(store.layout_index),
                            selected_state_available.eq(1),
                            transaction_mapped.eq(1),
                        ]
                        m.next = "STATE_READ_WAIT"
                    with m.Elif(layout_query_report_id != 0):
                        m.d.usb += layout_query_report_id.eq(0)
                        m.next = "QUERY_NO_ID_ISSUE"
                    with m.Else():
                        m.d.usb += [
                            output_index.eq(0),
                            output_started.eq(0),
                            emit_native.eq(1),
                            transaction_mapped.eq(0),
                            selected_state_available.eq(0),
                        ]
                        m.next = "OUTPUT_PRIME"

            with m.State("QUERY_NO_ID_ISSUE"):
                with m.If(~snapshot_matches):
                    m.d.usb += [
                        output_index.eq(0),
                        output_started.eq(0),
                        emit_native.eq(1),
                        transaction_mapped.eq(0),
                        selected_state_available.eq(0),
                    ]
                    m.next = "OUTPUT_PRIME"
                with m.Else():
                    m.d.comb += store.query_valid.eq(1)
                    with m.If(store.query_ready):
                        m.next = "QUERY_NO_ID_WAIT"

            with m.State("QUERY_NO_ID_WAIT"):
                with m.If(~snapshot_matches):
                    m.d.usb += [
                        output_index.eq(0),
                        output_started.eq(0),
                        emit_native.eq(1),
                        transaction_mapped.eq(0),
                        selected_state_available.eq(0),
                    ]
                    m.next = "OUTPUT_PRIME"
                with m.Elif(store.result_valid):
                    with m.If(store.layout_found & (store.layout_report_length == report_length)):
                        m.d.usb += [
                            selected_report_id.eq(0),
                            selected_state.eq(store.layout_index),
                            selected_state_available.eq(1),
                            transaction_mapped.eq(1),
                        ]
                        m.next = "STATE_READ_WAIT"
                    with m.Else():
                        m.d.usb += [
                            output_index.eq(0),
                            output_started.eq(0),
                            emit_native.eq(1),
                            transaction_mapped.eq(0),
                            selected_state_available.eq(0),
                        ]
                        m.next = "OUTPUT_PRIME"

            with m.State("STATE_READ_WAIT"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.next = "BASE_CAPTURE"

            with m.State("BASE_CAPTURE"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.usb += [
                        captured_raw_x.eq(state_record.x),
                        captured_raw_y.eq(state_record.y),
                        captured_raw_wheel.eq(state_record.wheel),
                        captured_raw_pan.eq(state_record.pan),
                        captured_raw_buttons.eq(state_record.buttons),
                        captured_raw_mask.eq(state_record.masks),
                        captured_raw_sequence.eq(state_record.sequence),
                        captured_raw_click_active.eq(state_record.click_active),
                        captured_raw_click_release_target.eq(state_record.click_release_target),
                        captured_raw_click_restore.eq(state_record.click_restore),
                        captured_raw_held_mask.eq(pad_record.held_mask),
                        *[
                            captured_raw_held_values[k].eq(pad_record.held_values[k])
                            for k in range(ABSOLUTE_CHANNELS)
                        ],
                        transaction_relative.eq(state_record_matches),
                        transaction_button.eq(state_motion_live.bit_select(selected_state, 1)),
                        transaction_mask.eq(state_buttons_live.bit_select(selected_state, 1)),
                        transaction_clear.eq(state_masks_live.bit_select(selected_state, 1)),
                        transaction_absolute.eq(state_absolute_live.bit_select(selected_state, 1)),
                        relative_targets_q.eq(relative_targets_report),
                        relative_flags_q.eq(self.relative_flags),
                        command_x_q.eq(command_x),
                        command_y_q.eq(command_y),
                        command_wheel_q.eq(command_wheel),
                        command_pan_q.eq(command_pan),
                        button_targets_q.eq(button_targets_report),
                        mask_targets_q.eq(mask_targets_report),
                        absolute_targets_q.eq(absolute_targets_report),
                        absolute_mask_q.eq(self.absolute_mask),
                        *[
                            absolute_values_q[k].eq(self.absolute_values[k])
                            for k in range(ABSOLUTE_CHANNELS)
                        ],
                        clear_valid_q.eq(self.clear_valid),
                        clear_flags_q.eq(self.clear_flags),
                    ]
                    m.next = "PREPARE"

            with m.State("PREPARE"):
                # No snapshot check here: LOOKUP_WAIT and every state after it
                # re-check the live snapshot, and the state commit is gated on
                # ~snapshot_lost. Checking here too put the map store's bank
                # select (active_bank -> active_* -> snapshot_matches) on the
                # clock enable of working_*, the other half of that critical path.
                m.d.usb += [
                    working_x.eq(Mux(relative_overflow, captured_x, candidate_x)),
                    working_y.eq(Mux(relative_overflow, captured_y, candidate_y)),
                    working_wheel.eq(Mux(relative_overflow, captured_wheel, candidate_wheel)),
                    working_pan.eq(Mux(relative_overflow, captured_pan, candidate_pan)),
                    working_buttons.eq(candidate_buttons),
                    working_mask.eq(candidate_mask),
                    working_held_mask.eq(candidate_held_mask),
                    *[
                        working_held_values[k].eq(candidate_held_values[k])
                        for k in range(ABSOLUTE_CHANNELS)
                    ],
                    transaction_relative.eq(relative_targets_q),
                    transaction_relative_admitted.eq(relative_admitted),
                    transaction_relative_overflow.eq(relative_overflow),
                    transaction_button.eq(button_targets_q),
                    transaction_mask.eq(mask_targets_q),
                    transaction_clear.eq(clear_valid_q),
                    transaction_absolute.eq(absolute_targets_q),
                    transaction_click_release.eq(
                        Mux(
                            button_targets_q,
                            (self.button_hold_ms != 0) & (self.button_buttons != 0),
                            Mux(
                                captured_click_release_due | clear_buttons,
                                0,
                                captured_click_active,
                            ),
                        )
                    ),
                    transaction_invalidated.eq(0),
                    state_write_click_release_target.eq(
                        Mux(
                            button_targets_q,
                            # +1: the press can land anywhere in the current
                            # millisecond, so counting from it alone gave
                            # (N-1, N] ms, and at High Speed a 1 ms hold could
                            # end one microframe later. This gives (N, N+1].
                            # On a NATIVE_ONLY map the hold also runs while the
                            # device is still, so a press that never rode a
                            # native report is released unseen; the firmware
                            # sends no timed click to a pad.
                            self.millisecond_count + self.button_hold_ms + 1,
                            captured_click_release_target,
                        )
                    ),
                    # A click releases to the mask held before it. While an
                    # earlier click is still active, that is the earlier
                    # click's baseline, not the current mask with its button
                    # in; the second release must not re-press the first.
                    state_write_click_restore.eq(
                        Mux(
                            button_targets_q,
                            Mux(
                                clear_buttons,
                                0,
                                Mux(
                                    captured_click_active,
                                    captured_click_restore,
                                    captured_buttons,
                                ),
                            ),
                            captured_click_restore,
                        )
                    ),
                    transaction_sequence.eq(
                        Mux(
                            clear_valid_q,
                            self.clear_command_sequence,
                            Mux(
                                mask_targets_q,
                                self.mask_command_sequence,
                                Mux(
                                    button_targets_q,
                                    self.button_command_sequence,
                                    Mux(
                                        absolute_targets_q,
                                        self.absolute_command_sequence,
                                        Mux(
                                            relative_admitted,
                                            self.relative_command_sequence,
                                            captured_sequence,
                                        ),
                                    ),
                                ),
                            ),
                        )
                    ),
                    entry_index.eq(0),
                ]
                # A suppressed transaction runs no field pipeline: relative
                # residuals are left in the record for the next native report.
                with m.If((snapshot_entry_count == 0) | transaction_suppressed):
                    m.d.usb += [
                        output_index.eq(0),
                        output_started.eq(0),
                        emit_native.eq(0),
                    ]
                    m.next = "OUTPUT_PRIME"
                with m.Else():
                    m.next = "LOOKUP_WAIT"

            with m.State("LOOKUP_WAIT"):
                # InjectionMapStore's synchronous read port and lookup-valid
                # pipeline both settle before this entry is consumed.
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.next = "CHECK_ENTRY"

            with m.State("CHECK_ENTRY"):
                m.d.comb += self._entry_snapshot_active.eq(1)
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.usb += [
                        entry_matches_q.eq(entry_snapshot_matches),
                        entry_class_q.eq(entry_snapshot_class),
                        entry_bit_offset_q.eq(entry.bit_offset),
                        entry_bit_width_q.eq(entry.bit_width),
                        entry_usage_q.eq(entry.usage),
                        entry_signed_q.eq((entry.flags & INJ_MAP_ENTRY_FLAG_SIGNED) != 0),
                        entry_axis_q.eq(entry_snapshot_axis),
                        entry_channel_q.eq(entry.channel[:3]),
                        entry_logical_minimum_q.eq(entry.logical_minimum),
                        entry_logical_maximum_q.eq(entry.logical_maximum),
                    ]
                    m.next = "DISPATCH_ENTRY"

            with m.State("DISPATCH_ENTRY"):
                m.d.comb += self._entry_dispatch_active.eq(1)
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    with m.If(entry_matches_q & (entry_class_q == 1)):
                        m.d.usb += bit_index.eq(0)
                        m.next = "MERGE_BUTTON_READ"
                    with m.Elif(entry_matches_q & (entry_class_q == 2)):
                        m.d.usb += [bit_index.eq(0), raw_field.eq(0)]
                        m.next = "EXTRACT_FIELD_READ"
                    with m.Elif(entry_matches_q & (entry_class_q == 3) & entry_channel_held):
                        # Held: write the value straight in, skipping EXTRACT /
                        # CALCULATE / COMMIT -- so no adder and no clamp. A
                        # released channel falls through: the working lane
                        # already holds the native bytes, so the physical value
                        # passes for free.
                        m.d.usb += [
                            bit_index.eq(0),
                            emitted_field.eq(held_value_selected),
                        ]
                        m.next = "INSERT_FIELD_READ"
                    with m.Else():
                        m.next = "NEXT_ENTRY"

            with m.State("EXTRACT_FIELD_READ"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.comb += [
                        buffer_read_address.eq(absolute_bit >> 3),
                        buffer_read_enable.eq(1),
                    ]
                    m.next = "EXTRACT_FIELD_CONSUME"

            with m.State("EXTRACT_FIELD_CONSUME"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.usb += raw_field.bit_select(bit_index, 1).eq(template_bit)
                    with m.If(bit_index == entry_bit_width_q - 1):
                        m.next = "CALCULATE_FIELD"
                    with m.Else():
                        m.d.usb += bit_index.eq(bit_index + 1)
                        m.next = "EXTRACT_FIELD_READ"

            with m.State("CALCULATE_FIELD"):
                m.d.comb += self._field_total_capture_active.eq(1)
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.usb += field_total_q.eq(total_wide)
                    m.next = "COMMIT_FIELD"

            with m.State("COMMIT_FIELD"):
                m.d.comb += self._field_commit_active.eq(1)
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.usb += emitted_field.eq(clamped_wide)
                    with m.If(entry_axis_q == 0):
                        m.d.usb += working_x.eq(residual_wide)
                    with m.Elif(entry_axis_q == 1):
                        m.d.usb += working_y.eq(residual_wide)
                    with m.Elif(entry_axis_q == 2):
                        m.d.usb += working_wheel.eq(residual_wide)
                    with m.Else():
                        m.d.usb += working_pan.eq(residual_wide)
                    m.d.usb += bit_index.eq(0)
                    m.next = "INSERT_FIELD_READ"

            with m.State("INSERT_FIELD_READ"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.comb += [
                        buffer_read_address.eq(absolute_bit >> 3),
                        buffer_read_enable.eq(1),
                    ]
                    m.next = "INSERT_FIELD_CONSUME"

            with m.State("INSERT_FIELD_CONSUME"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.usb += [
                        pending_buffer_address.eq(absolute_bit >> 3),
                        pending_buffer_word.eq(Cat(buffer_native_byte, inserted_working_byte)),
                    ]
                    m.next = "INSERT_FIELD_WRITE"

            with m.State("INSERT_FIELD_WRITE"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.comb += [
                        buffer_write_address.eq(pending_buffer_address),
                        buffer_write_data.eq(pending_buffer_word),
                        buffer_write_enable.eq(1),
                    ]
                    with m.If(bit_index == entry_bit_width_q - 1):
                        m.next = "NEXT_ENTRY"
                    with m.Else():
                        m.d.usb += bit_index.eq(bit_index + 1)
                        m.next = "INSERT_FIELD_READ"

            with m.State("MERGE_BUTTON_READ"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.comb += [
                        buffer_read_address.eq(absolute_bit >> 3),
                        buffer_read_enable.eq(1),
                    ]
                    m.next = "MERGE_BUTTON_CONSUME"

            with m.State("MERGE_BUTTON_CONSUME"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.usb += [
                        pending_buffer_address.eq(absolute_bit >> 3),
                        pending_buffer_word.eq(
                            Cat(
                                buffer_native_byte,
                                Mux(
                                    (entry_usage_q >= 1) & (button_usage_index < 64),
                                    merged_working_byte,
                                    buffer_working_byte,
                                ),
                            )
                        ),
                    ]
                    m.next = "MERGE_BUTTON_WRITE"

            with m.State("MERGE_BUTTON_WRITE"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.comb += [
                        buffer_write_address.eq(pending_buffer_address),
                        buffer_write_data.eq(pending_buffer_word),
                        buffer_write_enable.eq(1),
                    ]
                    with m.If(bit_index == entry_bit_width_q - 1):
                        m.next = "NEXT_ENTRY"
                    with m.Else():
                        m.d.usb += bit_index.eq(bit_index + 1)
                        m.next = "MERGE_BUTTON_READ"

            with m.State("NEXT_ENTRY"):
                with m.If(~snapshot_matches):
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    with m.If(entry_index == snapshot_entry_count - 1):
                        m.d.usb += [
                            output_index.eq(0),
                            output_started.eq(0),
                            emit_native.eq(0),
                        ]
                        m.next = "OUTPUT_PRIME"
                    with m.Else():
                        m.d.usb += entry_index.eq(entry_index + 1)
                        m.next = "LOOKUP_WAIT"

            with m.State("ABORT_MUTATION"):
                with m.If(transaction_stationary):
                    m.d.usb += [
                        transaction_relative.eq(0),
                        transaction_relative_admitted.eq(0),
                        transaction_relative_overflow.eq(0),
                        transaction_button.eq(0),
                        transaction_mask.eq(0),
                        transaction_clear.eq(0),
                        transaction_absolute.eq(0),
                        transaction_click_release.eq(0),
                        transaction_stationary.eq(0),
                        transaction_suppressed.eq(0),
                        transaction_mapped.eq(0),
                        transaction_invalidated.eq(0),
                    ]
                    m.next = "CAPTURE"
                with m.Else():
                    m.d.usb += [
                        output_index.eq(0),
                        output_started.eq(0),
                        emit_native.eq(1),
                        transaction_relative.eq(0),
                        transaction_relative_admitted.eq(0),
                        transaction_relative_overflow.eq(0),
                        transaction_button.eq(0),
                        transaction_mask.eq(0),
                        transaction_clear.eq(0),
                        transaction_suppressed.eq(0),
                        transaction_absolute.eq(0),
                        transaction_click_release.eq(0),
                        transaction_mapped.eq(0),
                        transaction_invalidated.eq(0),
                    ]
                    m.next = "OUTPUT_PRIME"

            with m.State("OUTPUT_PRIME"):
                snapshot_lost = transaction_mapped & ~snapshot_matches
                with m.If(snapshot_lost):
                    m.d.usb += transaction_invalidated.eq(1)
                    m.next = "ABORT_MUTATION"
                with m.Else():
                    m.d.comb += [
                        buffer_read_address.eq(0),
                        buffer_read_enable.eq(1),
                    ]
                    m.next = "OUTPUT"

            with m.State("OUTPUT"):
                snapshot_lost = transaction_mapped & ~snapshot_matches
                commit_allowed = transaction_mapped & ~transaction_invalidated & ~snapshot_lost
                # Suppressed: nothing is offered, every byte "accepts" itself, and
                # the final-byte handshake still commits the record and acks.
                m.d.comb += self.output_valid.eq(
                    ~(snapshot_lost & ~output_started) & ~transaction_suppressed
                )
                output_accept = (self.output_ready | transaction_suppressed) & ~(
                    snapshot_lost & ~output_started
                )
                final_accept = output_accept & self.output_last
                m.d.comb += [
                    self.relative_ready.eq(final_accept & commit_allowed & transaction_relative),
                    self.button_ready.eq(final_accept & commit_allowed & transaction_button),
                    self.mask_ready.eq(final_accept & commit_allowed & transaction_mask),
                    self.clear_ready.eq(final_accept & commit_allowed & transaction_clear),
                    self.absolute_ready.eq(final_accept & commit_allowed & transaction_absolute),
                    state_memory_write_enable.eq(
                        final_accept & commit_allowed & selected_state_available
                    ),
                ]
                with m.If(snapshot_lost & output_started):
                    m.d.usb += transaction_invalidated.eq(1)
                with m.If(snapshot_lost & ~output_started):
                    m.d.usb += transaction_invalidated.eq(1)
                    m.next = "ABORT_MUTATION"
                with m.Elif(output_accept):
                    with m.If(self.output_last):
                        # Whatever is on offer after this is a new command (or
                        # this one, unacked), and is owed a scan of its own.
                        m.d.usb += command_scanned.eq(0)
                        with m.If(commit_allowed & selected_state_available):
                            m.d.usb += [
                                state_valid.eq(state_valid | selected_state_mask),
                                state_motion_live.eq(
                                    Mux(
                                        transaction_clear
                                        & ((self.clear_flags & INJ_CLEAR_FLAG_MOTION) != 0),
                                        0,
                                        state_motion_live,
                                    )
                                    | selected_state_mask
                                ),
                                state_buttons_live.eq(
                                    Mux(
                                        transaction_clear
                                        & ((self.clear_flags & INJ_CLEAR_FLAG_BUTTONS) != 0),
                                        0,
                                        state_buttons_live,
                                    )
                                    | selected_state_mask
                                ),
                                state_masks_live.eq(
                                    Mux(
                                        transaction_clear
                                        & ((self.clear_flags & INJ_CLEAR_FLAG_PHYSICAL_MASKS) != 0),
                                        0,
                                        state_masks_live,
                                    )
                                    | selected_state_mask
                                ),
                                state_absolute_live.eq(
                                    Mux(
                                        transaction_clear
                                        & ((self.clear_flags & INJ_CLEAR_FLAG_ABSOLUTE) != 0),
                                        0,
                                        state_absolute_live,
                                    )
                                    | selected_state_mask
                                ),
                                self.pending_x.eq(working_x),
                                self.pending_y.eq(working_y),
                                self.pending_wheel.eq(working_wheel),
                                self.pending_pan.eq(working_pan),
                                self.injected_buttons.eq(working_buttons),
                                self.physical_mask.eq(working_mask),
                                self.held_mask.eq(working_held_mask),
                                # The pad record lands next cycle (see pad_write_pending).
                                pad_write_pending.eq(1),
                                self.last_committed_command_sequence.eq(transaction_sequence),
                            ]
                        with m.If(
                            commit_allowed
                            & selected_state_available
                            & transaction_relative_overflow
                        ):
                            m.d.usb += overflow_committed.eq(1)
                        with m.If(
                            commit_allowed
                            & (
                                transaction_relative_admitted
                                | transaction_button
                                | transaction_mask
                                | transaction_clear
                                | transaction_absolute
                            )
                        ):
                            m.d.usb += self.command_committed.eq(1)
                        with m.If(commit_allowed & transaction_absolute):
                            m.d.usb += self.absolute_commit_pulse.eq(1)
                        m.d.usb += [
                            transaction_relative.eq(0),
                            transaction_relative_admitted.eq(0),
                            transaction_relative_overflow.eq(0),
                            transaction_button.eq(0),
                            transaction_mask.eq(0),
                            transaction_clear.eq(0),
                            transaction_absolute.eq(0),
                            transaction_click_release.eq(0),
                            transaction_stationary.eq(0),
                            transaction_suppressed.eq(0),
                            transaction_mapped.eq(0),
                            transaction_invalidated.eq(0),
                            output_started.eq(0),
                        ]
                        with m.If(
                            commit_allowed & selected_state_available & ~transaction_stationary
                        ):
                            m.d.usb += cache_copy_index.eq(0)
                            m.next = "CACHE_COPY_PRIME"
                        with m.Else():
                            m.next = "CAPTURE"
                    with m.Else():
                        m.d.comb += [
                            buffer_read_address.eq(output_index + 1),
                            buffer_read_enable.eq(1),
                        ]
                        m.d.usb += [
                            output_index.eq(output_index + 1),
                            output_started.eq(1),
                            transaction_invalidated.eq(transaction_invalidated | snapshot_lost),
                        ]

            with m.State("CACHE_COPY_PRIME"):
                m.d.comb += [
                    buffer_read_address.eq(0),
                    buffer_read_enable.eq(1),
                ]
                m.next = "CACHE_COPY"

            with m.State("CACHE_COPY"):
                m.d.comb += template_cache_write_enable.eq(1)
                with m.If(cache_copy_index == report_length - 1):
                    m.next = "CAPTURE"
                with m.Else():
                    m.d.comb += [
                        buffer_read_address.eq(cache_copy_index + 1),
                        buffer_read_enable.eq(1),
                    ]
                    m.d.usb += cache_copy_index.eq(cache_copy_index + 1)

        with m.If(overflow_committed & (self.command_overflow != (1 << 32) - 1)):
            m.d.usb += self.command_overflow.eq(self.command_overflow + 1)

        # After the FSM, so it wins over CAPTURE clearing the flag on the same
        # edge: a map activated mid-walk restarts it from slot 0.
        with m.If(store.activated):
            m.d.usb += seed_restart.eq(1)

        with m.If(store.invalidate):
            m.d.usb += [
                state_valid.eq(0),
                state_motion_live.eq(0),
                state_buttons_live.eq(0),
                state_masks_live.eq(0),
                state_absolute_live.eq(0),
                seed_pending.eq(0),
                seed_restart.eq(0),
            ]

        return m
