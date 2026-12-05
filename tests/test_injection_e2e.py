import zlib
from dataclasses import replace

import pytest
from _descriptor_store_helpers import seed_descriptor
from amaranth import Elaboratable, Module
from amaranth.sim import Simulator

from hurra_cynthion.descriptors import DescriptorStore
from hurra_cynthion.gateware import ReportInjectionDataPlane
from hurra_cynthion.injection_map import MapError
from hurra_cynthion.injection_wire import (
    INJ_ABSOLUTE_FLAG_HAT,
    INJ_ABSOLUTE_FLAG_LX,
    INJ_MAP_ENTRY_CHANNEL_HAT,
    INJ_MAP_ENTRY_CHANNEL_LT,
    INJ_MAP_ENTRY_CHANNEL_LX,
    INJ_MAP_ENTRY_CHANNEL_LY,
    INJ_MAP_ENTRY_CHANNEL_RT,
    INJ_MAP_ENTRY_CHANNEL_RX,
    INJ_MAP_ENTRY_CHANNEL_RY,
    INJ_MAP_ENTRY_FLAG_BUTTON,
    INJ_MAP_ENTRY_FLAG_RELATIVE,
    INJ_MAP_ENTRY_FLAG_SIGNED,
    INJ_MAP_ENTRY_FLAG_X,
    INJ_MAP_FLAG_NATIVE_ONLY,
    INJ_MAP_STATUS_ERROR_NONE,
    INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED,
    INJ_RELATIVE_FLAG_WHEEL,
    INJ_RELATIVE_FLAG_X,
    INJ_TYPE_ABSOLUTE,
    INJ_TYPE_BUTTON_STATE,
    INJ_TYPE_DESCRIPTOR_FRAGMENT,
    INJ_TYPE_MAP_BEGIN,
    INJ_TYPE_MAP_COMMIT,
    INJ_TYPE_MAP_ENTRY,
    INJ_TYPE_MAP_STATUS,
    INJ_TYPE_RELATIVE,
    INJ_TYPE_REPORT_FRAGMENT,
    INJ_TYPE_TELEMETRY_CONFIG,
    AbsolutePayload,
    ButtonStatePayload,
    DescriptorFragmentPayload,
    MapBeginPayload,
    MapCommitPayload,
    MapEntryPayload,
    MapStatusPayload,
    RelativePayload,
    ReportFragmentPayload,
)


class IntegrationHarness(Elaboratable):
    def __init__(self) -> None:
        self.store = DescriptorStore()
        self.plane = ReportInjectionDataPlane(self.store, max_fields=8)

    def elaborate(self, platform) -> Module:
        del platform
        m = Module()
        m.submodules.store = self.store
        m.submodules.plane = self.plane
        return m


def test_data_plane_exposes_only_addressed_spi_payload_seams() -> None:
    harness = IntegrationHarness()
    plane = harness.plane

    assert not hasattr(plane, "tx_payload")
    assert not hasattr(plane, "rx_payload")
    assert len(plane.tx_payload_request) == 1
    assert len(plane.tx_payload_address) == 5
    assert len(plane.tx_payload_response) == 1
    assert len(plane.tx_payload_data) == 8
    assert len(plane.rx_payload_address) == 5
    assert len(plane.rx_payload_data) == 8


def relative_x_entry(*, descriptor_generation: int, report_length: int = 1) -> MapEntryPayload:
    return MapEntryPayload(
        descriptor_generation=descriptor_generation,
        map_generation=1,
        entry_index=0,
        interface_number=0,
        endpoint_number=1,
        report_id=0,
        usage_page=0x01,
        usage=0x30,
        bit_offset=0,
        bit_width=8,
        flags=(INJ_MAP_ENTRY_FLAG_SIGNED | INJ_MAP_ENTRY_FLAG_RELATIVE | INJ_MAP_ENTRY_FLAG_X),
        logical_minimum=-127,
        logical_maximum=127,
        report_length=report_length,
        channel=0,
    )


def pad_entries(*, descriptor_generation: int) -> list[MapEntryPayload]:
    """Buttons @0, unsigned LX @8 and LY @16, 4-bit hat @24; report length 4."""
    common = {
        "descriptor_generation": descriptor_generation,
        "map_generation": 1,
        "interface_number": 0,
        "endpoint_number": 1,
        "report_id": 0,
        "report_length": 4,
    }
    return [
        MapEntryPayload(
            entry_index=0,
            usage_page=0x09,
            usage=1,
            bit_offset=0,
            bit_width=8,
            flags=INJ_MAP_ENTRY_FLAG_BUTTON,
            logical_minimum=0,
            logical_maximum=1,
            channel=0,
            **common,
        ),
        MapEntryPayload(
            entry_index=1,
            usage_page=0x01,
            usage=0x30,
            bit_offset=8,
            bit_width=8,
            flags=0,
            logical_minimum=0,
            logical_maximum=255,
            channel=INJ_MAP_ENTRY_CHANNEL_LX,
            **common,
        ),
        MapEntryPayload(
            entry_index=2,
            usage_page=0x01,
            usage=0x31,
            bit_offset=16,
            bit_width=8,
            flags=0,
            logical_minimum=0,
            logical_maximum=255,
            channel=INJ_MAP_ENTRY_CHANNEL_LY,
            **common,
        ),
        MapEntryPayload(
            entry_index=3,
            usage_page=0x01,
            usage=0x39,
            bit_offset=24,
            bit_width=4,
            flags=0,
            logical_minimum=0,
            logical_maximum=7,
            channel=INJ_MAP_ENTRY_CHANNEL_HAT,
            **common,
        ),
    ]


async def initialize(ctx, plane, *, link_ready: int = 1) -> None:
    ctx.set(plane.session_active, 1)
    ctx.set(plane.link_ready, link_ready)
    ctx.set(plane.tx_ready, 1)
    await ctx.tick("usb")


async def send_rx(ctx, plane, type_: int, payload: bytes, *, sequence: int = 0) -> None:
    ctx.set(plane.rx_type, type_)
    ctx.set(plane.rx_sequence, sequence)
    ctx.set(plane.rx_payload_data, 0)
    ctx.set(plane.rx_valid, 1)
    next_data = None
    for _ in range(20_000):
        if next_data is not None:
            ctx.set(plane.rx_payload_data, next_data)
        next_data = (
            payload[ctx.get(plane.rx_payload_address)]
            if ctx.get(plane.rx_payload_read_enable)
            else None
        )
        if ctx.get(plane.rx_ready):
            await ctx.tick("usb")
            ctx.set(plane.rx_valid, 0)
            return
        await ctx.tick("usb")
    raise AssertionError(f"RX type 0x{type_:02x} was not accepted")


async def commit_entries(
    ctx,
    harness,
    entries: list[MapEntryPayload],
    *,
    sequence_start: int = 1,
    begin_flags: int = 0,
    commit_flags: int | None = None,
) -> None:
    """MAP_BEGIN -> MAP_ENTRY* -> MAP_COMMIT through the real decode path.

    The MCU mirrors begin metadata into commit, so ``commit_flags`` defaults to
    ``begin_flags``; pass it explicitly to prove the commit copy is ignored.
    """
    plane = harness.plane
    canonical = b"".join(entry.to_bytes() for entry in entries)
    layouts = {
        (entry.interface_number, entry.endpoint_number, entry.report_id) for entry in entries
    }
    metadata = {
        "descriptor_generation": entries[0].descriptor_generation,
        "map_generation": entries[0].map_generation,
        "entry_count": len(entries),
        "layout_count": len(layouts),
        "entries_crc32": zlib.crc32(canonical),
    }
    await send_rx(
        ctx,
        plane,
        INJ_TYPE_MAP_BEGIN,
        MapBeginPayload(flags=begin_flags, **metadata).to_bytes(),
        sequence=sequence_start,
    )
    for index, entry in enumerate(entries):
        await send_rx(
            ctx,
            plane,
            INJ_TYPE_MAP_ENTRY,
            entry.to_bytes(),
            sequence=(sequence_start + 1 + index) & 0xFF,
        )
    await send_rx(
        ctx,
        plane,
        INJ_TYPE_MAP_COMMIT,
        MapCommitPayload(
            flags=begin_flags if commit_flags is None else commit_flags, **metadata
        ).to_bytes(),
        sequence=(sequence_start + 1 + len(entries)) & 0xFF,
    )
    for _ in range(8_000):
        await ctx.tick("usb")
        if ctx.get(plane.map_store.commit_ack):
            assert ctx.get(plane.map_store.commit_error) == MapError.NONE
            assert ctx.get(plane.map_store.active_valid)
            return
    raise AssertionError("decoded map commit did not complete")


async def commit_map(
    ctx,
    harness,
    entry: MapEntryPayload,
    *,
    sequence_start: int = 1,
    begin_flags: int = 0,
    commit_flags: int | None = None,
) -> None:
    await commit_entries(
        ctx,
        harness,
        [entry],
        sequence_start=sequence_start,
        begin_flags=begin_flags,
        commit_flags=commit_flags,
    )


async def commit_empty_map(
    ctx,
    harness,
    *,
    descriptor_generation: int,
    map_generation: int,
    sequence_start: int = 1,
) -> None:
    """Commit a zero-entry, zero-layout map through the real SPI decode path.

    ``InjectionMapStore`` accepts this deliberately: MAP_BEGIN diverts straight to
    CLEAR_OCCUPANCY and then ACCEPT, with no MAP_ENTRY frames in between.
    """
    plane = harness.plane
    metadata = {
        "descriptor_generation": descriptor_generation,
        "map_generation": map_generation,
        "entry_count": 0,
        "layout_count": 0,
        "flags": 0,
        # zlib.crc32(b"") == 0 == CRC32_INIT ^ CRC32_XOROUT.
        "entries_crc32": zlib.crc32(b""),
    }
    await send_rx(
        ctx,
        plane,
        INJ_TYPE_MAP_BEGIN,
        MapBeginPayload(**metadata).to_bytes(),
        sequence=sequence_start,
    )
    await send_rx(
        ctx,
        plane,
        INJ_TYPE_MAP_COMMIT,
        MapCommitPayload(**metadata).to_bytes(),
        sequence=(sequence_start + 1) & 0xFF,
    )
    for _ in range(8_000):
        await ctx.tick("usb")
        if ctx.get(plane.map_store.commit_ack):
            assert ctx.get(plane.map_store.commit_error) == MapError.NONE
            assert ctx.get(plane.map_store.active_valid)
            assert ctx.get(plane.map_store.active_layout_count) == 0
            return
    raise AssertionError("empty map commit did not complete")


async def drive_relative(
    ctx,
    plane,
    *,
    x: int,
    sequence: int = 1,
    rx_sequence: int | None = None,
    map_generation: int = 1,
) -> None:
    payload = RelativePayload(
        lease_generation=1,
        map_generation=map_generation,
        command_sequence=sequence,
        target_frame=0,
        interface_number=0,
        endpoint_number=1,
        report_id=0,
        flags=INJ_RELATIVE_FLAG_X,
        x=x,
        y=0,
        wheel=0,
        pan=0,
        hold_ms=0,
    ).to_bytes()
    await send_rx(
        ctx,
        plane,
        INJ_TYPE_RELATIVE,
        payload,
        sequence=sequence & 0xFF if rx_sequence is None else rx_sequence,
    )


async def drive_absolute(
    ctx,
    plane,
    *,
    mask: int,
    values: dict[int, int] | None = None,
    sequence: int = 1,
    rx_sequence: int | None = None,
    map_generation: int = 1,
    report_id: int = 0,
) -> None:
    """Offer one ABSOLUTE frame. ``values`` is keyed by MAP_ENTRY_CHANNEL."""
    values = values or {}
    payload = AbsolutePayload(
        lease_generation=1,
        map_generation=map_generation,
        command_sequence=sequence,
        hold_ms=0,
        interface_number=0,
        endpoint_number=1,
        report_id=report_id,
        flags=mask,
        lx=values.get(INJ_MAP_ENTRY_CHANNEL_LX, 0),
        ly=values.get(INJ_MAP_ENTRY_CHANNEL_LY, 0),
        rx=values.get(INJ_MAP_ENTRY_CHANNEL_RX, 0),
        ry=values.get(INJ_MAP_ENTRY_CHANNEL_RY, 0),
        lt=values.get(INJ_MAP_ENTRY_CHANNEL_LT, 0),
        rt=values.get(INJ_MAP_ENTRY_CHANNEL_RT, 0),
        hat=values.get(INJ_MAP_ENTRY_CHANNEL_HAT, 0),
    ).to_bytes()
    await send_rx(
        ctx,
        plane,
        INJ_TYPE_ABSOLUTE,
        payload,
        sequence=sequence & 0xFF if rx_sequence is None else rx_sequence,
    )


async def push_report(
    ctx,
    plane,
    payload: bytes,
    *,
    interface: int = 0,
    endpoint: int = 1,
) -> None:
    ctx.set(plane.report_interface, interface)
    ctx.set(plane.report_endpoint, endpoint)
    for index, byte in enumerate(payload):
        ctx.set(plane.report_valid, 1)
        ctx.set(plane.report_data, byte)
        ctx.set(plane.report_first, index == 0)
        ctx.set(plane.report_last, index == len(payload) - 1)
        for _ in range(20_000):
            if ctx.get(plane.report_ready):
                break
            await ctx.tick("usb")
        else:
            raise AssertionError("native report was not accepted")
        await ctx.tick("usb")
    ctx.set(plane.report_valid, 0)
    ctx.set(plane.report_first, 0)
    ctx.set(plane.report_last, 0)


async def request_tx_byte(ctx, plane, address: int) -> int:
    ctx.set(plane.tx_payload_address, address)
    ctx.set(plane.tx_payload_request, 1)
    assert not ctx.get(plane.tx_payload_response)
    await ctx.tick("usb")
    ctx.set(plane.tx_payload_request, 0)
    for _ in range(8):
        if ctx.get(plane.tx_payload_response):
            value = ctx.get(plane.tx_payload_data)
            await ctx.tick("usb")
            assert not ctx.get(plane.tx_payload_response)
            return value
        await ctx.tick("usb")
    raise AssertionError("TX payload response did not arrive")


async def wait_for_output(ctx, plane) -> None:
    for _ in range(20_000):
        if ctx.get(plane.output_valid):
            return
        await ctx.tick("usb")
    raise AssertionError("integrated output did not become valid")


async def drain_output(ctx, plane, length: int) -> bytes:
    result = bytearray()
    ctx.set(plane.output_ready, 1)
    for _ in range(20_000):
        if ctx.get(plane.output_valid):
            assert ctx.get(plane.output_first) == (len(result) == 0)
            result.append(ctx.get(plane.output_data))
            if len(result) == length:
                assert ctx.get(plane.output_last)
                await ctx.tick("usb")
                ctx.set(plane.output_ready, 0)
                return bytes(result)
            assert not ctx.get(plane.output_last)
        await ctx.tick("usb")
    raise AssertionError("integrated output report did not complete")


def run_simulation(bench) -> None:
    harness = IntegrationHarness()
    simulation = Simulator(harness)
    simulation.add_clock(1e-6, domain="usb")

    async def wrapped(ctx) -> None:
        await bench(ctx, harness)

    simulation.add_testbench(wrapped)
    simulation.run()


def test_no_mcu_native_report_is_forwarded_byte_for_byte() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane, link_ready=0)
        native = bytes([0xA5, 0x5A, 0xC3])
        await push_report(ctx, plane, native, interface=2, endpoint=3)
        emitted = await drain_output(ctx, plane, len(native))
        assert emitted == native
        assert ctx.get(plane.output_interface) == 2
        assert ctx.get(plane.output_endpoint) == 3
        assert not ctx.get(plane.map_store.active_valid)

    run_simulation(bench)


def test_committed_map_and_relative_command_mutate_exactly_one_accepted_report() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        await drive_relative(ctx, plane, x=10, sequence=0x21)
        await push_report(ctx, plane, bytes([5]))
        emitted = await drain_output(ctx, plane, 1)
        assert emitted == bytes([15])
        ctx.set(plane.rx_valid, 0)
        assert ctx.get(plane.accepted_report_count) == 1
        assert ctx.get(plane.command_commit_count) == 1

        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([5])

    run_simulation(bench)


def test_duplicate_relative_transport_sequence_executes_exactly_once() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        await drive_relative(ctx, plane, x=10, sequence=0x21)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([15])
        await drive_relative(ctx, plane, x=10, sequence=0x21)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([5])
        assert ctx.get(plane.duplicate_rx_count) == 1
        assert ctx.get(plane.command_commit_count) == 1
        assert ctx.get(plane.last_rx_sequence) == 0x21

    run_simulation(bench)


def test_stale_relative_transport_sequence_is_rejected_without_blocking_native() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        await drive_relative(ctx, plane, x=10, sequence=0x40)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([15])
        await drive_relative(ctx, plane, x=20, sequence=0x3F)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([5])
        assert ctx.get(plane.stale_rx_count) == 1
        assert ctx.get(plane.command_commit_count) == 1
        assert ctx.get(plane.last_rx_sequence) == 0x40

    run_simulation(bench)


def test_forward_sequence_gap_is_accepted_once_and_counted() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        await drive_relative(ctx, plane, x=10, sequence=0x04)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([15])
        await drive_relative(ctx, plane, x=20, sequence=0x07)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([25])
        await ctx.tick("usb")  # sequence_gap_count counts a cycle after consumption
        assert ctx.get(plane.sequence_gap_count) == 1
        assert ctx.get(plane.command_commit_count) == 2
        assert ctx.get(plane.last_rx_sequence) == 0x07

    run_simulation(bench)


def test_transport_sequence_wrap_from_ff_to_zero_is_forward() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry, sequence_start=0xFC)

        await drive_relative(ctx, plane, x=10, sequence=0xFF)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([15])
        await drive_relative(ctx, plane, x=20, sequence=0x00)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([25])
        assert ctx.get(plane.duplicate_rx_count) == 0
        assert ctx.get(plane.stale_rx_count) == 0
        assert ctx.get(plane.sequence_gap_count) == 0
        assert ctx.get(plane.last_rx_sequence) == 0

    run_simulation(bench)


def test_link_loss_resets_sequence_window_and_first_recovered_map_frame_reseeds() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)
        await drive_relative(ctx, plane, x=10, sequence=0x70)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([15])
        assert ctx.get(plane.rx_sequence_valid)

        ctx.set(plane.link_ready, 0)
        await ctx.tick("usb")
        assert not ctx.get(plane.rx_sequence_valid)
        ctx.set(plane.link_ready, 1)
        await ctx.tick("usb")

        await commit_map(ctx, harness, entry, sequence_start=0x02)
        await drive_relative(ctx, plane, x=20, sequence=0x05)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([25])
        assert ctx.get(plane.last_rx_sequence) == 0x05

    run_simulation(bench)


def test_duplicate_map_entry_transport_sequence_is_drained_without_republication() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        canonical = entry.to_bytes()
        metadata = {
            "descriptor_generation": entry.descriptor_generation,
            "map_generation": entry.map_generation,
            "entry_count": 1,
            "layout_count": 1,
            "flags": 0,
            "entries_crc32": zlib.crc32(canonical),
        }

        await send_rx(
            ctx,
            plane,
            INJ_TYPE_MAP_BEGIN,
            MapBeginPayload(**metadata).to_bytes(),
            sequence=1,
        )
        await send_rx(ctx, plane, INJ_TYPE_MAP_ENTRY, canonical, sequence=2)
        await send_rx(ctx, plane, INJ_TYPE_MAP_ENTRY, canonical, sequence=2)
        await send_rx(
            ctx,
            plane,
            INJ_TYPE_MAP_COMMIT,
            MapCommitPayload(**metadata).to_bytes(),
            sequence=3,
        )
        for _ in range(8_000):
            await ctx.tick("usb")
            if ctx.get(plane.map_store.commit_ack):
                assert ctx.get(plane.map_store.commit_error) == MapError.NONE
                assert ctx.get(plane.map_store.active_valid)
                assert ctx.get(plane.map_store.active_entry_count) == 1
                assert ctx.get(plane.duplicate_rx_count) == 1
                return
        raise AssertionError("sequence-filtered map commit did not complete")

    run_simulation(bench)


def test_sequence_classification_is_stable_while_command_stalls_and_clears_on_loss() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        # Occupy the engine's bounded command slot without supplying a report.
        await drive_relative(ctx, plane, x=10, sequence=0x04)
        stalled_payload = RelativePayload(
            lease_generation=1,
            map_generation=1,
            command_sequence=0x05,
            target_frame=0,
            interface_number=0,
            endpoint_number=1,
            report_id=0,
            flags=INJ_RELATIVE_FLAG_X,
            x=20,
            y=0,
            wheel=0,
            pan=0,
            hold_ms=0,
        ).to_bytes()
        ctx.set(plane.rx_type, INJ_TYPE_RELATIVE)
        ctx.set(plane.rx_sequence, 0x05)
        ctx.set(plane.rx_payload_data, 0)
        ctx.set(plane.rx_valid, 1)
        next_data = None
        for _ in range(20_000):
            if next_data is not None:
                ctx.set(plane.rx_payload_data, next_data)
            next_data = (
                stalled_payload[ctx.get(plane.rx_payload_address)]
                if ctx.get(plane.rx_payload_read_enable)
                else None
            )
            if ctx.get(plane.sequence_class_valid):
                break
            assert not ctx.get(plane.rx_ready)
            await ctx.tick("usb")
        else:
            raise AssertionError("stalled command was not classified")

        snapshot = (
            ctx.get(plane.sequence_class_allowed),
            ctx.get(plane.sequence_class_duplicate),
            ctx.get(plane.sequence_class_stale),
            ctx.get(plane.sequence_class_gap),
        )
        assert snapshot == (1, 0, 0, 0)
        for _ in range(8):
            await ctx.tick("usb")
            assert ctx.get(plane.sequence_class_valid)
            assert (
                ctx.get(plane.sequence_class_allowed),
                ctx.get(plane.sequence_class_duplicate),
                ctx.get(plane.sequence_class_stale),
                ctx.get(plane.sequence_class_gap),
            ) == snapshot
            assert not ctx.get(plane.rx_ready)

        ctx.set(plane.link_ready, 0)
        await ctx.tick("usb")
        assert not ctx.get(plane.sequence_class_valid)
        assert not ctx.get(plane.sequence_class_allowed)
        assert not ctx.get(plane.sequence_class_duplicate)
        assert not ctx.get(plane.sequence_class_stale)
        assert not ctx.get(plane.sequence_class_gap)
        ctx.set(plane.rx_valid, 0)

    run_simulation(bench)


def test_link_loss_clears_pending_command_and_old_map_without_blocking_native() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        await drive_relative(ctx, plane, x=100, sequence=0x22)
        await push_report(ctx, plane, bytes([100]))
        await wait_for_output(ctx, plane)
        assert not ctx.get(plane.rx_ready)
        assert ctx.get(plane.command_commit_count) == 0

        ctx.set(plane.link_ready, 0)
        await ctx.tick("usb")
        assert not ctx.get(plane.map_store.active_valid)
        ctx.set(plane.rx_valid, 0)
        assert await drain_output(ctx, plane, 1) == bytes([100])
        assert ctx.get(plane.command_commit_count) == 0
        assert ctx.get(plane.engine.pending_x) == 0

        ctx.set(plane.link_ready, 1)
        await ctx.tick("usb")
        assert not ctx.get(plane.map_store.active_valid)
        await push_report(ctx, plane, bytes([7]))
        assert await drain_output(ctx, plane, 1) == bytes([7])

    run_simulation(bench)


def test_descriptor_generation_change_invalidates_old_map_and_residual_state() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        await drive_relative(ctx, plane, x=200, sequence=0x23)
        await push_report(ctx, plane, bytes([0]))
        assert await drain_output(ctx, plane, 1) == bytes([127])
        ctx.set(plane.rx_valid, 0)
        assert ctx.get(plane.engine.pending_x) == 73

        ctx.set(harness.store.clear, 1)
        await ctx.tick("usb")
        ctx.set(harness.store.clear, 0)
        assert not ctx.get(plane.map_store.active_valid)
        ctx.set(plane.sof_tick, 1)
        await ctx.tick("usb")
        ctx.set(plane.sof_tick, 0)
        for _ in range(32):
            await ctx.tick("usb")
            assert not ctx.get(plane.output_valid)

        await push_report(ctx, plane, bytes([9]))
        assert await drain_output(ctx, plane, 1) == bytes([9])

    run_simulation(bench)


def test_endpoint_backpressure_defers_command_and_residual_commit_until_retry() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        await drive_relative(ctx, plane, x=100, sequence=0x24)
        await push_report(ctx, plane, bytes([100]))
        await wait_for_output(ctx, plane)
        held = (
            ctx.get(plane.output_data),
            ctx.get(plane.output_first),
            ctx.get(plane.output_last),
            ctx.get(plane.output_interface),
            ctx.get(plane.output_endpoint),
        )
        for _ in range(8):
            assert (
                ctx.get(plane.output_data),
                ctx.get(plane.output_first),
                ctx.get(plane.output_last),
                ctx.get(plane.output_interface),
                ctx.get(plane.output_endpoint),
            ) == held
            assert not ctx.get(plane.rx_ready)
            assert ctx.get(plane.engine.pending_x) == 0
            assert ctx.get(plane.command_commit_count) == 0
            assert ctx.get(plane.accepted_report_count) == 0
            await ctx.tick("usb")

        assert await drain_output(ctx, plane, 1) == bytes([127])
        ctx.set(plane.rx_valid, 0)
        assert ctx.get(plane.engine.pending_x) == 73
        assert ctx.get(plane.command_commit_count) == 1
        assert ctx.get(plane.accepted_report_count) == 1

    run_simulation(bench)


def test_monitoring_congestion_never_changes_authoritative_report_stream() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        ctx.set(plane.tx_ready, 0)

        for value in (0x11, 0x22, 0x33):
            await push_report(ctx, plane, bytes([value]), interface=3, endpoint=4)
            assert await drain_output(ctx, plane, 1) == bytes([value])

        assert ctx.get(plane.monitor.monitoring_drops) == 1

        await push_report(ctx, plane, bytes([0x44]), interface=2, endpoint=3)
        await wait_for_output(ctx, plane)
        held = (
            ctx.get(plane.output_valid),
            ctx.get(plane.output_data),
            ctx.get(plane.output_first),
            ctx.get(plane.output_last),
            ctx.get(plane.output_interface),
            ctx.get(plane.output_endpoint),
        )
        for tx_ready in (0, 1, 0, 1):
            ctx.set(plane.tx_ready, tx_ready)
            ctx.set(plane.output_ready, 0)
            assert ctx.get(plane.monitor.report_ready) == 0
            assert (
                ctx.get(plane.output_valid),
                ctx.get(plane.output_data),
                ctx.get(plane.output_first),
                ctx.get(plane.output_last),
                ctx.get(plane.output_interface),
                ctx.get(plane.output_endpoint),
            ) == held
            await ctx.tick("usb")

        assert await drain_output(ctx, plane, 1) == bytes([0x44])

    run_simulation(bench)


def test_tx_fill_locks_one_producer_and_only_releases_it_after_safe_queue() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        ctx.set(plane.link_ready, 1)
        ctx.set(plane.session_active, 0)
        ctx.set(plane.tx_ready, 0)
        ctx.set(plane.output_ready, 1)
        await ctx.tick("usb")

        await seed_descriptor(
            ctx,
            harness.store,
            dtype=0x22,
            index=0,
            w_index=2,
            data=bytes(range(19)),
        )
        await push_report(ctx, plane, bytes([0xA5, 0x5A]), interface=3, endpoint=4)
        for _ in range(128):
            if ctx.get(plane.tx_valid):
                break
            await ctx.tick("usb")
        else:
            raise AssertionError("monitor producer never raised tx_valid")
        assert ctx.get(plane.tx_type) == INJ_TYPE_REPORT_FRAGMENT

        ctx.set(plane.tx_fill_start, 1)
        await ctx.tick("usb")
        ctx.set(plane.tx_fill_start, 0)
        assert not ctx.get(plane.monitor.message_ready)

        monitor_payload = bytes(
            [await request_tx_byte(ctx, plane, address) for address in range(26)]
        )
        assert (
            monitor_payload
            == ReportFragmentPayload(
                descriptor_generation=0,
                interface_number=3,
                endpoint_number=4,
                report_id=0,
                offset=0,
                total=2,
                data=b"\xa5\x5a" + bytes(15),
            ).to_bytes()
        )

        # A higher-priority descriptor becomes valid after the monitor frame
        # has started filling. It must not splice into the addressed payload.
        ctx.set(plane.session_active, 1)
        for _ in range(2_000):
            assert ctx.get(plane.tx_type) == INJ_TYPE_REPORT_FRAGMENT
            assert not ctx.get(plane.monitor.message_ready)
            assert not ctx.get(plane.descriptor_export.message_ready)
            if ctx.get(plane.descriptor_export.message_valid):
                break
            await ctx.tick("usb")
        else:
            raise AssertionError("descriptor producer never became valid")

        for address, expected in enumerate(monitor_payload):
            assert ctx.get(plane.tx_type) == INJ_TYPE_REPORT_FRAGMENT
            assert await request_tx_byte(ctx, plane, address) == expected

        ctx.set(plane.tx_ready, 1)
        assert ctx.get(plane.monitor.message_ready)
        assert not ctx.get(plane.descriptor_export.message_ready)
        await ctx.tick("usb")
        ctx.set(plane.tx_ready, 0)
        await ctx.tick("usb")
        assert ctx.get(plane.tx_valid)
        assert ctx.get(plane.tx_type) == INJ_TYPE_DESCRIPTOR_FRAGMENT
        ctx.set(plane.tx_fill_start, 1)
        await ctx.tick("usb")
        ctx.set(plane.tx_fill_start, 0)
        descriptor_payload = bytes(
            [await request_tx_byte(ctx, plane, address) for address in range(26)]
        )
        assert (
            descriptor_payload
            == DescriptorFragmentPayload(
                descriptor_generation=0,
                interface_number=2,
                offset=0,
                total=19,
                data=bytes(range(18)),
            ).to_bytes()
        )

    run_simulation(bench)


def test_map_status_addressed_payload_is_exact_and_zero_filled() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        for _ in range(128):
            if ctx.get(plane.tx_valid):
                break
            await ctx.tick("usb")
        else:
            raise AssertionError("MAP_STATUS never became valid")
        assert ctx.get(plane.tx_type) == INJ_TYPE_MAP_STATUS

        ctx.set(plane.tx_ready, 0)
        ctx.set(plane.tx_fill_start, 1)
        await ctx.tick("usb")
        ctx.set(plane.tx_fill_start, 0)
        payload = bytes([await request_tx_byte(ctx, plane, address) for address in range(26)])
        expected = MapStatusPayload(
            descriptor_generation=entry.descriptor_generation,
            map_generation=entry.map_generation,
            active_map_generation=entry.map_generation,
            entry_index=0xFF,
            status=INJ_MAP_STATUS_STATUS_COMMIT_ACCEPTED,
            error=INJ_MAP_STATUS_ERROR_NONE,
            flags=0,
            entries_crc32=zlib.crc32(entry.to_bytes()),
        ).to_bytes()
        assert payload == expected
        assert payload[14:] == bytes(12)

    run_simulation(bench)


def test_link_loss_cancels_pending_descriptor_response_before_retry() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        ctx.set(plane.link_ready, 1)
        ctx.set(plane.session_active, 0)
        ctx.set(plane.tx_ready, 0)
        await ctx.tick("usb")
        descriptor = bytes(range(19))
        await seed_descriptor(
            ctx,
            harness.store,
            dtype=0x22,
            index=0,
            w_index=2,
            data=descriptor,
        )
        ctx.set(plane.session_active, 1)
        await ctx.tick("usb")
        for _ in range(2_000):
            if ctx.get(plane.tx_valid):
                break
            await ctx.tick("usb")
        else:
            raise AssertionError("descriptor producer never became valid")

        ctx.set(plane.tx_fill_start, 1)
        await ctx.tick("usb")
        ctx.set(plane.tx_fill_start, 0)
        ctx.set(plane.tx_payload_address, 8)
        ctx.set(plane.tx_payload_request, 1)
        await ctx.tick("usb")
        ctx.set(plane.tx_payload_request, 0)
        assert not ctx.get(plane.tx_payload_response)

        ctx.set(plane.link_ready, 0)
        await ctx.tick("usb")
        assert not ctx.get(plane.tx_valid)
        assert not ctx.get(plane.tx_payload_response)
        for _ in range(4):
            await ctx.tick("usb")
            assert not ctx.get(plane.tx_payload_response)

        ctx.set(plane.link_ready, 1)
        for _ in range(2_000):
            if ctx.get(plane.tx_valid):
                break
            await ctx.tick("usb")
        else:
            raise AssertionError("descriptor producer did not recover after link loss")
        assert ctx.get(plane.tx_type) == INJ_TYPE_DESCRIPTOR_FRAGMENT
        ctx.set(plane.tx_fill_start, 1)
        await ctx.tick("usb")
        ctx.set(plane.tx_fill_start, 0)
        payload = bytes([await request_tx_byte(ctx, plane, address) for address in range(26)])
        assert (
            payload
            == DescriptorFragmentPayload(
                descriptor_generation=0,
                interface_number=2,
                offset=0,
                total=len(descriptor),
                data=descriptor[:18],
            ).to_bytes()
        )

    run_simulation(bench)


def test_link_loss_aborts_partial_rx_staging_before_decode_and_keeps_native_fail_open() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        payload = RelativePayload(
            lease_generation=1,
            map_generation=1,
            command_sequence=0x7777,
            target_frame=0,
            interface_number=0,
            endpoint_number=1,
            report_id=0,
            flags=INJ_RELATIVE_FLAG_X,
            x=-10,
            y=0,
            wheel=0,
            pan=0,
            hold_ms=0,
        ).to_bytes()
        ctx.set(plane.rx_type, INJ_TYPE_RELATIVE)
        ctx.set(plane.rx_sequence, 0x77)
        ctx.set(plane.rx_valid, 1)
        next_data = None
        reads = 0
        for _ in range(128):
            if next_data is not None:
                ctx.set(plane.rx_payload_data, next_data)
            if ctx.get(plane.rx_payload_read_enable):
                next_data = payload[ctx.get(plane.rx_payload_address)]
                reads += 1
            if reads >= 10:
                break
            await ctx.tick("usb")
        else:
            raise AssertionError("partial RX staging never started")
        assert reads < 26
        assert not ctx.get(plane.rx_ready)

        ctx.set(plane.link_ready, 0)
        assert ctx.get(plane.rx_ready)
        await ctx.tick("usb")
        ctx.set(plane.rx_valid, 0)
        for _ in range(4):
            await ctx.tick("usb")

        assert not ctx.get(plane.map_store.active_valid)
        assert not ctx.get(plane.engine.relative_valid)
        assert ctx.get(plane.engine.pending_x) == 0
        assert ctx.get(plane.command_commit_count) == 0
        assert ctx.get(plane.last_rx_sequence) != 0x77

        await push_report(ctx, plane, bytes([0x35]))
        assert await drain_output(ctx, plane, 1) == bytes([0x35])

    run_simulation(bench)


def test_exact_byte_staging_preserves_signed_relative_and_map_entry_fields() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)

        assert ctx.get(plane.map_store.active_valid)
        assert ctx.get(plane.map_store.active_generation) == entry.map_generation
        await drive_relative(ctx, plane, x=-10, sequence=0x31)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([0xFB])
        assert ctx.get(plane.command_commit_count) == 1

    run_simulation(bench)


def test_empty_map_commit_keeps_native_report_relay_alive() -> None:
    # Reachability through the real SPI decode path: a MAP_BEGIN/MAP_COMMIT pair
    # with no MAP_ENTRY frames in between is accepted with MapError.NONE. If the
    # stationary scan then fails to terminate, report_ready stays low and the
    # passthrough stops relaying entirely.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        descriptor_generation = ctx.get(harness.store.descriptor_generation)
        entry = relative_x_entry(descriptor_generation=descriptor_generation)
        await commit_map(ctx, harness, entry)

        # Leave a valid state record behind, so the scan has a slot to walk.
        await drive_relative(ctx, plane, x=10, sequence=0x21)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([15])
        ctx.set(plane.rx_valid, 0)

        await commit_empty_map(
            ctx,
            harness,
            descriptor_generation=descriptor_generation,
            map_generation=entry.map_generation + 1,
            sequence_start=0x30,
        )

        ctx.set(plane.sof_tick, 1)
        await ctx.tick("usb")
        ctx.set(plane.sof_tick, 0)

        for index in range(3):
            native = bytes([0x40 + index])
            await push_report(ctx, plane, native)
            assert await drain_output(ctx, plane, 1) == native

    run_simulation(bench)


async def send_in_window_rejected(
    ctx,
    plane,
    *,
    rx_sequence: int,
    map_generation: int = 9,
    command_sequence: int = 0x11,
) -> dict[str, int]:
    """Send a frame that is in window but whose content is rejected.

    A map generation the FPGA never activated makes ``command_fresh`` false, so
    the frame is drained as ``invalid_rx`` without executing. Returns the
    classification sampled on the acceptance cycle, then advances one cycle so
    the registered window and counter updates have landed on return.
    """
    await drive_relative(
        ctx,
        plane,
        x=10,
        sequence=command_sequence,
        rx_sequence=rx_sequence,
        map_generation=map_generation,
    )
    ctx.set(plane.rx_valid, 0)
    classification = {
        "allowed": ctx.get(plane.sequence_class_allowed),
        "duplicate": ctx.get(plane.sequence_class_duplicate),
        "stale": ctx.get(plane.sequence_class_stale),
        "gap": ctx.get(plane.sequence_class_gap),
    }
    await ctx.tick("usb")
    return classification


def test_in_window_rejected_frames_advance_the_sequence_window() -> None:
    # A frame whose content is rejected still consumed a transport slot, so the
    # window must move past it. "Act on the payload" and "advance the window"
    # are distinct predicates; the field is named last_rx_sequence.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry, sequence_start=0x0D)
        assert ctx.get(plane.last_rx_sequence) == 0x0F

        # delta 3 from 0x0F, so this is also a counted forward gap.
        classification = await send_in_window_rejected(ctx, plane, rx_sequence=0x12)

        assert classification == {"allowed": 1, "duplicate": 0, "stale": 0, "gap": 1}
        assert ctx.get(plane.last_rx_sequence) == 0x12
        assert ctx.get(plane.invalid_rx_count) == 1
        await ctx.tick("usb")  # sequence_gap_count counts a cycle after consumption
        assert ctx.get(plane.sequence_gap_count) == 1
        assert ctx.get(plane.command_commit_count) == 0

    run_simulation(bench)


def test_long_burst_of_rejected_frames_never_locks_out_the_sequence_window() -> None:
    # The regression test. Previously the window froze at the last *accepted*
    # frame while the sender kept incrementing, so frame #128 reached delta 0x80
    # and every frame after it - including recovery frames - classified STALE.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry, sequence_start=0x01)
        sequence = ctx.get(plane.last_rx_sequence)

        for index in range(200):
            sequence = (sequence + 1) & 0xFF
            classification = await send_in_window_rejected(ctx, plane, rx_sequence=sequence)
            assert classification["allowed"] == 1, f"locked out at frame {index}"
            assert classification["stale"] == 0, f"stale at frame {index}"
            assert ctx.get(plane.last_rx_sequence) == sequence, f"window froze at frame {index}"

        assert ctx.get(plane.stale_rx_count) == 0
        assert ctx.get(plane.invalid_rx_count) == 200
        assert ctx.get(plane.command_commit_count) == 0

        # And the link is still usable afterwards: a full map upload still commits.
        recovery = replace(
            relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation)),
            map_generation=2,
        )
        await commit_map(ctx, harness, recovery, sequence_start=(sequence + 1) & 0xFF)

    run_simulation(bench)


def test_unsupported_message_type_advances_window_without_action() -> None:
    # TELEMETRY_CONFIG is legal on the wire (design spec 8.2) but absent from
    # supported_rx, so it is drained as invalid. It must still move the window.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry, sequence_start=0x0D)
        before = ctx.get(plane.invalid_rx_count)

        await send_rx(ctx, plane, INJ_TYPE_TELEMETRY_CONFIG, bytes(26), sequence=0x10)
        ctx.set(plane.rx_valid, 0)
        await ctx.tick("usb")

        assert ctx.get(plane.invalid_rx_count) == before + 1
        assert ctx.get(plane.map_store.busy) == 0
        assert ctx.get(plane.last_rx_sequence) == 0x10

    run_simulation(bench)


def test_stale_and_duplicate_sequences_cannot_move_the_window_backwards() -> None:
    # Boundary-delta coverage for the gateware classifier, standing in for the
    # third leg of the cross-language equivalence testing in Task 4.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry, sequence_start=0x0D)

        # Advance the window using a frame whose content is rejected.
        await send_in_window_rejected(ctx, plane, rx_sequence=0x10)
        assert ctx.get(plane.last_rx_sequence) == 0x10

        # delta 0xFF and delta 0x81: both stale, neither may pull the window back.
        for rx_sequence in (0x0F, 0x91):
            stale_before = ctx.get(plane.stale_rx_count)
            classification = await send_in_window_rejected(ctx, plane, rx_sequence=rx_sequence)
            assert classification["stale"] == 1, hex(rx_sequence)
            assert classification["allowed"] == 0, hex(rx_sequence)
            assert ctx.get(plane.stale_rx_count) == stale_before + 1, hex(rx_sequence)
            assert ctx.get(plane.last_rx_sequence) == 0x10, hex(rx_sequence)

        # delta 0x00 is a duplicate: not executed and window unmoved, even though
        # this replay carries a now-valid command.
        duplicate_before = ctx.get(plane.duplicate_rx_count)
        await drive_relative(ctx, plane, x=10, sequence=0x11, rx_sequence=0x10)
        ctx.set(plane.rx_valid, 0)
        assert ctx.get(plane.sequence_class_duplicate) == 1
        await ctx.tick("usb")
        assert ctx.get(plane.duplicate_rx_count) == duplicate_before + 1
        assert ctx.get(plane.command_commit_count) == 0
        assert ctx.get(plane.last_rx_sequence) == 0x10

    run_simulation(bench)


def test_a_command_for_a_boot_protocol_endpoint_is_dropped_not_left_blocking_the_queue() -> None:
    """The engine passes a boot endpoint's reports through and never acks a command.

    Left fresh, a RELATIVE for that endpoint would wait in the one-deep RX queue
    for an ack that never comes, blocking every later command -- including ones
    for an interface still in report protocol.
    """

    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)
        ctx.set(plane.boot_protocol, 1 << 1)
        await ctx.tick("usb")
        before = ctx.get(plane.invalid_rx_count)
        await drive_relative(ctx, plane, x=10, sequence=0x21)
        for _ in range(2):
            await ctx.tick("usb")
        assert ctx.get(plane.invalid_rx_count) == before + 1
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([5])
        assert ctx.get(plane.command_commit_count) == 0

        ctx.set(plane.boot_protocol, 0)
        await ctx.tick("usb")
        await drive_relative(ctx, plane, x=10, sequence=0x22)
        await push_report(ctx, plane, bytes([5]))
        assert await drain_output(ctx, plane, 1) == bytes([15])

    run_simulation(bench)


def test_map_begin_flags_reach_the_store_and_commit_flags_are_ignored() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(
            ctx,
            harness,
            entry,
            begin_flags=INJ_MAP_FLAG_NATIVE_ONLY,
            commit_flags=INJ_MAP_FLAG_NATIVE_ONLY,
        )
        assert ctx.get(plane.map_store.active_native_only) == 1

        # Only MAP_BEGIN's flags count: a commit that claims NATIVE_ONLY for a
        # map begun without it changes nothing.
        await commit_map(
            ctx,
            harness,
            replace(entry, map_generation=2),
            sequence_start=4,
            begin_flags=0,
            commit_flags=INJ_MAP_FLAG_NATIVE_ONLY,
        )
        assert ctx.get(plane.map_store.active_generation) == 2
        assert ctx.get(plane.map_store.active_native_only) == 0

    run_simulation(bench)


def test_absolute_frame_is_decoded_and_offered_to_the_engine() -> None:
    # Before this an ABSOLUTE drained as invalid_rx, silently.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        engine = plane.engine
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)
        before = ctx.get(plane.invalid_rx_count)

        await drive_absolute(
            ctx,
            plane,
            mask=INJ_ABSOLUTE_FLAG_LX | INJ_ABSOLUTE_FLAG_HAT,
            values={INJ_MAP_ENTRY_CHANNEL_LX: -300, INJ_MAP_ENTRY_CHANNEL_HAT: 8},
            sequence=0x21,
        )
        for _ in range(2):
            await ctx.tick("usb")

        assert ctx.get(engine.absolute_valid) == 1
        assert ctx.get(engine.absolute_interface) == 0
        assert ctx.get(engine.absolute_endpoint) == 1
        assert ctx.get(engine.absolute_report_id) == 0
        assert ctx.get(engine.absolute_mask) == INJ_ABSOLUTE_FLAG_LX | INJ_ABSOLUTE_FLAG_HAT
        assert ctx.get(engine.absolute_values[INJ_MAP_ENTRY_CHANNEL_LX]) == -300
        assert ctx.get(engine.absolute_values[INJ_MAP_ENTRY_CHANNEL_HAT]) == 8
        assert ctx.get(engine.absolute_values[INJ_MAP_ENTRY_CHANNEL_RY]) == 0
        assert ctx.get(engine.absolute_command_sequence) == 0x21
        assert ctx.get(plane.invalid_rx_count) == before

    run_simulation(bench)


def test_an_absolute_for_a_boot_protocol_endpoint_is_dropped_as_stale() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)
        ctx.set(plane.boot_protocol, 1 << 1)
        await ctx.tick("usb")
        before = ctx.get(plane.invalid_rx_count)

        await drive_absolute(ctx, plane, mask=INJ_ABSOLUTE_FLAG_LX, sequence=0x21)
        for _ in range(2):
            await ctx.tick("usb")

        assert ctx.get(plane.invalid_rx_count) == before + 1
        assert ctx.get(plane.engine.absolute_valid) == 0

    run_simulation(bench)


def test_an_absolute_with_a_stale_map_generation_is_dropped_not_queued() -> None:
    # command_fresh fails on the generation mismatch, so the frame drains as
    # invalid_rx instead of waiting for an ack no layout would ever give. A FRESH
    # command for a layout the active map lacks is the engine's to detect: see
    # test_a_fresh_command_for_a_layout_the_map_lacks_is_dropped_not_left_staged.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        entry = relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_map(ctx, harness, entry)
        before = ctx.get(plane.invalid_rx_count)

        await drive_absolute(ctx, plane, mask=INJ_ABSOLUTE_FLAG_LX, sequence=0x21, map_generation=2)
        for _ in range(2):
            await ctx.tick("usb")

        assert ctx.get(plane.invalid_rx_count) == before + 1
        assert ctx.get(plane.engine.absolute_valid) == 0

    run_simulation(bench)


def test_native_only_absolute_commands_ack_without_a_report_and_never_block_the_queue() -> None:
    """Two ABSOLUTEs a slot apart on a still NATIVE_ONLY pad both commit.

    The plane's RX staging is one deep: a command that cannot ack blocks every
    later frame. On a NATIVE_ONLY layout the ack must come with nothing on the
    wire, within the 125 us (7,500 cycle) slot before the next frame.
    """

    async def bench(ctx, harness) -> None:
        plane = harness.plane
        engine = plane.engine
        await initialize(ctx, plane)
        entries = pad_entries(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_entries(ctx, harness, entries, begin_flags=INJ_MAP_FLAG_NATIVE_ONLY)
        assert ctx.get(plane.map_store.active_native_only) == 1

        for sequence, lx in ((0x21, 200), (0x22, 10)):
            await drive_absolute(
                ctx,
                plane,
                mask=INJ_ABSOLUTE_FLAG_LX,
                values={INJ_MAP_ENTRY_CHANNEL_LX: lx},
                sequence=sequence,
            )
            ctx.set(plane.sof_tick, 1)
            await ctx.tick("usb")
            ctx.set(plane.sof_tick, 0)
            for _ in range(7_500):
                assert not ctx.get(plane.output_valid)
                if not ctx.get(engine.absolute_valid):
                    break
                await ctx.tick("usb")
            else:
                raise AssertionError(f"ABSOLUTE 0x{sequence:02x} was not acked within one slot")

        assert ctx.get(plane.invalid_rx_count) == 0
        assert ctx.get(plane.command_commit_count) == 2
        assert ctx.get(plane.synthesized_report_count) == 0
        assert ctx.get(plane.accepted_report_count) == 0
        assert ctx.get(engine.held_mask) == INJ_ABSOLUTE_FLAG_LX

        await push_report(ctx, plane, bytes([0x00, 50, 60, 0x00]))
        assert await drain_output(ctx, plane, 4) == bytes([0x00, 10, 60, 0x00])
        assert ctx.get(plane.accepted_report_count) == 1
        assert ctx.get(plane.mutated_report_count) == 0

    run_simulation(bench)


def test_a_fresh_command_for_a_layout_the_map_lacks_is_dropped_not_left_staged() -> None:
    # command_fresh checks link, session and map generation, not layout
    # membership, so this frame used to wait for an ack no record could give and
    # block every later command and map upload behind the one-deep queue.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        engine = plane.engine
        await initialize(ctx, plane)
        entries = pad_entries(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_entries(ctx, harness, entries, begin_flags=INJ_MAP_FLAG_NATIVE_ONLY)
        before = ctx.get(plane.invalid_rx_count)

        await drive_absolute(ctx, plane, mask=INJ_ABSOLUTE_FLAG_LX, sequence=0x31, report_id=2)
        for _ in range(7_500):
            if not ctx.get(engine.absolute_valid):
                break
            await ctx.tick("usb")
        else:
            raise AssertionError("the unservable ABSOLUTE was still staged after one slot")
        await ctx.tick("usb")
        assert ctx.get(plane.invalid_rx_count) == before + 1
        assert ctx.get(plane.command_commit_count) == 0

        # The queue is free again: the next command, for a real layout, commits.
        await drive_absolute(
            ctx,
            plane,
            mask=INJ_ABSOLUTE_FLAG_LX,
            values={INJ_MAP_ENTRY_CHANNEL_LX: 200},
            sequence=0x32,
        )
        for _ in range(7_500):
            if not ctx.get(engine.absolute_valid):
                break
            await ctx.tick("usb")
        else:
            raise AssertionError("the following ABSOLUTE was not acked within one slot")
        assert ctx.get(plane.command_commit_count) == 1
        assert ctx.get(plane.invalid_rx_count) == before + 1
        assert ctx.get(engine.held_mask) == INJ_ABSOLUTE_FLAG_LX

    run_simulation(bench)


def test_a_burst_of_pad_commands_inside_one_frame_all_commit_without_a_sof() -> None:
    # SPI delivers a frame every 125 us (7,500 cycles); a still device used to
    # retire a command only on the 1 ms SOF tick, so the third frame of a burst
    # met a full queue and was dropped by the link. No sof_tick is pulsed here.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        engine = plane.engine
        await initialize(ctx, plane)
        entries = pad_entries(descriptor_generation=ctx.get(harness.store.descriptor_generation))
        await commit_entries(ctx, harness, entries, begin_flags=INJ_MAP_FLAG_NATIVE_ONLY)

        burst = (
            (0x41, INJ_ABSOLUTE_FLAG_LX, 200),
            (0x42, INJ_ABSOLUTE_FLAG_LX, 10),
            (0x43, 0, 0),  # release
        )
        for sequence, mask, lx in burst:
            await drive_absolute(
                ctx, plane, mask=mask, values={INJ_MAP_ENTRY_CHANNEL_LX: lx}, sequence=sequence
            )
            for _ in range(7_500):
                assert not ctx.get(plane.output_valid)
                if not ctx.get(engine.absolute_valid):
                    break
                await ctx.tick("usb")
            else:
                raise AssertionError(f"ABSOLUTE 0x{sequence:02x} was not acked within one slot")

        assert ctx.get(plane.command_commit_count) == 3
        assert ctx.get(plane.invalid_rx_count) == 0
        assert ctx.get(engine.held_mask) == 0

        await push_report(ctx, plane, bytes([0x00, 50, 60, 0x00]))
        assert await drain_output(ctx, plane, 4) == bytes([0x00, 50, 60, 0x00])

    run_simulation(bench)


async def _wait_until_unstaged(ctx, valid, what: str) -> None:
    for _ in range(7_500):
        if not ctx.get(valid):
            return
        await ctx.tick("usb")
    raise AssertionError(f"{what} was still staged after one slot")


def test_a_fresh_command_on_an_empty_map_is_dropped_not_left_staged() -> None:
    # A zero-layout map is never scanned, so before the engine gave the verdict
    # in CAPTURE a command carrying its generation sat in the one-deep queue,
    # and the MAP_BEGIN that would recover the link waited behind it.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        await commit_empty_map(
            ctx,
            harness,
            descriptor_generation=ctx.get(harness.store.descriptor_generation),
            map_generation=5,
        )
        before = ctx.get(plane.invalid_rx_count)
        for sequence in (0x10, 0x11):
            await drive_relative(ctx, plane, x=10, sequence=sequence, map_generation=5)
            await _wait_until_unstaged(ctx, plane.engine.relative_valid, "RELATIVE")
            await ctx.tick("usb")
        assert ctx.get(plane.invalid_rx_count) == before + 2
        assert ctx.get(plane.command_commit_count) == 0

    run_simulation(bench)


def test_a_zero_relative_to_a_still_mouse_is_acked_not_dropped() -> None:
    # The scan used to skip a RELATIVE whose flagged fields were all zero, so
    # it was declared unserved and dropped, although the native path acks it.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        await commit_map(
            ctx,
            harness,
            relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation)),
        )
        before = ctx.get(plane.invalid_rx_count)
        await drive_relative(ctx, plane, x=0, sequence=0x21)
        assert await drain_output(ctx, plane, 1) == bytes([0])
        await _wait_until_unstaged(ctx, plane.engine.relative_valid, "zero RELATIVE")
        assert ctx.get(plane.command_commit_count) == 1
        assert ctx.get(plane.invalid_rx_count) == before

    run_simulation(bench)


def test_a_residual_that_never_drains_does_not_flood_or_hide_an_unservable_command() -> None:
    # A wheel residual on an X-only layout never drains, so its slot is always
    # pending. Scans run for an offered command used to stop at that slot every
    # time: reports went out back to back at relay speed and the scan never
    # reached the verdict for a command no layout carries.
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        await commit_map(
            ctx,
            harness,
            relative_x_entry(descriptor_generation=ctx.get(harness.store.descriptor_generation)),
        )
        ctx.set(plane.output_ready, 1)

        async def relative(sequence: int, endpoint: int, flags: int, x: int, wheel: int) -> None:
            payload = RelativePayload(
                lease_generation=1,
                map_generation=1,
                command_sequence=sequence,
                target_frame=0,
                interface_number=0,
                endpoint_number=endpoint,
                report_id=0,
                flags=flags,
                x=x,
                y=0,
                wheel=wheel,
                pan=0,
                hold_ms=0,
            ).to_bytes()
            await send_rx(ctx, plane, INJ_TYPE_RELATIVE, payload, sequence=sequence)

        await relative(0x20, 1, INJ_RELATIVE_FLAG_WHEEL, 0, 5)
        await _wait_until_unstaged(ctx, plane.engine.relative_valid, "wheel RELATIVE")
        before = ctx.get(plane.invalid_rx_count)

        await relative(0x21, 2, INJ_RELATIVE_FLAG_X, 10, 0)
        reports = 0
        for _ in range(20_000):  # no SOF: residuals must not move at all
            if ctx.get(plane.output_valid) and ctx.get(plane.output_last):
                reports += 1
            await ctx.tick("usb")
        assert reports == 0
        assert not ctx.get(plane.engine.relative_valid)
        assert ctx.get(plane.invalid_rx_count) == before + 1

    run_simulation(bench)


def _mouse_entries(*, descriptor_generation: int) -> list[MapEntryPayload]:
    """Left button at bit 0, signed X in byte 1; report length 2."""
    x = replace(
        relative_x_entry(descriptor_generation=descriptor_generation, report_length=2),
        entry_index=1,
        bit_offset=8,
    )
    button = MapEntryPayload(
        descriptor_generation=descriptor_generation,
        map_generation=1,
        entry_index=0,
        interface_number=0,
        endpoint_number=1,
        report_id=0,
        usage_page=0x09,
        usage=1,
        bit_offset=0,
        bit_width=1,
        flags=INJ_MAP_ENTRY_FLAG_BUTTON,
        logical_minimum=0,
        logical_maximum=1,
        report_length=2,
        channel=0,
    )
    return [button, x]


async def _pulse_sof(ctx, plane, count: int) -> None:
    for _ in range(count):
        ctx.set(plane.sof_tick, 1)
        await ctx.tick("usb")
        ctx.set(plane.sof_tick, 0)
        for _ in range(40):
            await ctx.tick("usb")
            assert not ctx.get(plane.output_valid), "a report went out early"


def test_millisecond_count_follows_frames_at_full_speed_and_microframes_at_high_speed() -> None:
    async def bench(ctx, harness) -> None:
        plane = harness.plane
        start = ctx.get(plane.millisecond_count)
        for _ in range(3):
            ctx.set(plane.sof_tick, 1)
            await ctx.tick("usb")
            ctx.set(plane.sof_tick, 0)
            await ctx.tick("usb")
        assert ctx.get(plane.millisecond_count) == start + 3

        ctx.set(plane.high_speed, 1)
        await ctx.tick("usb")
        await ctx.tick("usb")
        for tick in range(1, 17):
            ctx.set(plane.sof_tick, 1)
            await ctx.tick("usb")
            ctx.set(plane.sof_tick, 0)
            await ctx.tick("usb")
            assert ctx.get(plane.millisecond_count) == start + 3 + tick // 8

    run_simulation(bench)


def _timed_click_on_an_idle_mouse(*, high_speed: bool, phase: int, hold_ms: int) -> None:
    # The mouse NAKs while idle, so no native report arrives after the press.
    # The hold is counted in host frame time, not reports, so the release
    # still goes out on time. ``phase`` frame ticks pass before the press, so
    # at High Speed it lands anywhere in the millisecond; however it lands,
    # the hold lasts more than ``hold_ms`` and at most one millisecond more.
    ticks_per_ms = 8 if high_speed else 1

    async def bench(ctx, harness) -> None:
        plane = harness.plane
        await initialize(ctx, plane)
        ctx.set(plane.high_speed, int(high_speed))
        await commit_entries(
            ctx,
            harness,
            _mouse_entries(descriptor_generation=ctx.get(harness.store.descriptor_generation)),
        )
        await _pulse_sof(ctx, plane, phase)
        payload = ButtonStatePayload(
            lease_generation=1,
            map_generation=1,
            command_sequence=0x51,
            target_frame=0,
            interface_number=0,
            endpoint_number=1,
            report_id=0,
            flags=0,
            buttons=1,
            hold_ms=hold_ms,
        ).to_bytes()
        await send_rx(ctx, plane, INJ_TYPE_BUTTON_STATE, payload, sequence=0x51)
        assert await drain_output(ctx, plane, 2) == bytes([0x01, 0x00])
        ctx.set(plane.rx_valid, 0)
        assert ctx.get(plane.command_commit_count) == 1

        ctx.set(plane.output_ready, 1)
        ticks = 0
        for ticks in range(1, (hold_ms + 2) * ticks_per_ms + 1):  # noqa: B007
            ctx.set(plane.sof_tick, 1)
            await ctx.tick("usb")
            ctx.set(plane.sof_tick, 0)
            released = False
            for _ in range(400):
                if ctx.get(plane.output_valid):
                    released = True
                    break
                await ctx.tick("usb")
            if released:
                break
        else:
            raise AssertionError("the timed click was never released")
        assert hold_ms * ticks_per_ms < ticks <= (hold_ms + 1) * ticks_per_ms, ticks
        assert await drain_output(ctx, plane, 2) == bytes([0x00, 0x00])

    run_simulation(bench)


@pytest.mark.parametrize("hold_ms", [1, 3])
def test_a_timed_click_on_an_idle_full_speed_mouse_releases_after_its_hold(hold_ms) -> None:
    _timed_click_on_an_idle_mouse(high_speed=False, phase=0, hold_ms=hold_ms)


@pytest.mark.parametrize("phase", [0, 3, 7])
@pytest.mark.parametrize("hold_ms", [1, 3])
def test_a_timed_click_on_an_idle_high_speed_mouse_releases_after_its_hold(phase, hold_ms) -> None:
    # Phase 7 is the worst case: the count ticks one microframe after the
    # press. Counting from it alone ended a 1 ms hold 125 us later.
    _timed_click_on_an_idle_mouse(high_speed=True, phase=phase, hold_ms=hold_ms)
