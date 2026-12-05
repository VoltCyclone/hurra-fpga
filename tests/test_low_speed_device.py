"""The AUX clone presents a Low Speed device as Low Speed.

LUNA only honours ``low_speed_only`` on a ULPI bus (a raw UTMI bus forces Full
Speed), so these drive ``USBDevice`` through a bare ULPI pin set. Nothing
answers on it; what matters is the PHY configuration LUNA asks for.
"""

from types import SimpleNamespace

from amaranth import Module, Signal
from amaranth.sim import Simulator
from luna.gateware.interface.utmi import UTMIOperatingMode
from luna.gateware.usb.usb2 import USBSpeed
from luna.gateware.usb.usb2.device import USBDevice

from hurra_cynthion import luna_compat


def _ulpi_bus() -> SimpleNamespace:
    def pin(width: int = 1) -> SimpleNamespace:
        return SimpleNamespace(i=Signal(width), o=Signal(width), oe=Signal())

    return SimpleNamespace(data=pin(8), dir=pin(), nxt=pin(), stp=pin(), rst=pin(), clk=pin())


def _phy_config(
    *, low_speed_only: int, full_speed_only: int, boot_low_speed_only: int | None = None
) -> dict[str, int]:
    """PHY settings after connecting. ``boot_low_speed_only`` is the speed the
    clone first comes up with while disconnected, before the request changes."""
    luna_compat.install()
    device = USBDevice(bus=_ulpi_bus(), handle_clocking=False)
    m = Module()
    m.submodules.device = device
    result: dict[str, int] = {}

    async def bench(ctx) -> None:
        ctx.set(device.full_speed_only, full_speed_only)
        if boot_low_speed_only is not None:
            ctx.set(device.low_speed_only, boot_low_speed_only)
            for _ in range(2_000):
                await ctx.tick("usb")
        ctx.set(device.low_speed_only, low_speed_only)
        for _ in range(16):
            await ctx.tick("usb")
        ctx.set(device.connect, 1)
        for _ in range(2_000):
            await ctx.tick("usb")
        utmi = device.utmi
        result.update(
            speed=ctx.get(device.speed),
            xcvr_select=ctx.get(utmi.xcvr_select),
            term_select=ctx.get(utmi.term_select),
            op_mode=ctx.get(utmi.op_mode),
            dp_pulldown=ctx.get(utmi.dp_pulldown),
            dm_pulldown=ctx.get(utmi.dm_pulldown),
        )

    simulation = Simulator(m)
    simulation.add_clock(1 / 60e6, domain="usb")
    simulation.add_testbench(bench)
    simulation.run()
    return result


def test_low_speed_clone_selects_the_usb3343_ls_peripheral_setting() -> None:
    # USB334x Table 5.1, Peripheral LS: XcvrSelect 10b, TermSelect 1, OpMode
    # 00, no pull-downs. That enables the 1.5 kOhm pull-up on D-, which is what
    # makes the PC enumerate the clone as Low Speed.
    assert _phy_config(low_speed_only=1, full_speed_only=1) == {
        "speed": USBSpeed.LOW,
        "xcvr_select": 0b10,
        "term_select": 1,
        "op_mode": 0,
        "dp_pulldown": 0,
        "dm_pulldown": 0,
    }


def test_full_speed_clone_is_unchanged() -> None:
    config = _phy_config(low_speed_only=0, full_speed_only=1)
    assert config["speed"] == USBSpeed.FULL
    assert config["xcvr_select"] == 0b01
    assert config["term_select"] == 1


def test_low_speed_requested_after_boot_still_attaches_as_low_speed() -> None:
    # The common case: the FPGA boots with no device (Full Speed), and the
    # first device to attach is Low Speed. LUNA's sequencer applied
    # low_speed_only only just after reset, so the clone attached with the
    # Full Speed pull-up.
    config = _phy_config(low_speed_only=1, full_speed_only=1, boot_low_speed_only=0)
    assert config["speed"] == USBSpeed.LOW
    assert config["xcvr_select"] == 0b10
    assert config["term_select"] == 1


def test_full_speed_after_a_low_speed_request_attaches_as_full_speed() -> None:
    config = _phy_config(low_speed_only=0, full_speed_only=1, boot_low_speed_only=1)
    assert config["speed"] == USBSpeed.FULL
    assert config["xcvr_select"] == 0b01


# --- Through MouseCloneDevice and the production top -------------------------
#
# The tests above build a bare USBDevice and install the LUNA fixes themselves,
# so they say nothing about whether the clone does. These go through the code
# that ships: the clone's own install() call, its pass-through of the speed
# request, and the top's wiring from the host's negotiated speed.


def _restore_upstream_luna(monkeypatch) -> None:
    """Undo install() for one test, so only the clone's own call can fix LUNA.

    install() rebinds module globals for the whole process, so an earlier test
    would otherwise hide a missing call in device.py.
    """
    import importlib

    upstream_timer = luna_compat.USBInterpacketTimer.__mro__[1]
    upstream_sequencer = luna_compat.USBResetSequencer.__mro__[1]
    for name in luna_compat._TIMER_MODULES:
        monkeypatch.setattr(importlib.import_module(name), "USBInterpacketTimer", upstream_timer)
    for name in luna_compat._RESET_SEQUENCER_MODULES:
        monkeypatch.setattr(importlib.import_module(name), "USBResetSequencer", upstream_sequencer)


def _clone(monkeypatch):
    """A MouseCloneDevice on a bare ULPI bus, and the LUNA USBDevice inside it."""
    from amaranth import Elaboratable

    from hurra_cynthion import device as clone_module
    from hurra_cynthion.descriptors import DescriptorStore

    _restore_upstream_luna(monkeypatch)
    built: list[USBDevice] = []

    class RecordingUSBDevice(USBDevice):
        def __init__(self, *args, **kwargs) -> None:
            # The fake bus has no PHY clock to recover; the sim drives "usb".
            super().__init__(*args, handle_clocking=False, **kwargs)
            built.append(self)

    monkeypatch.setattr(clone_module, "USBDevice", RecordingUSBDevice)

    store = DescriptorStore()
    dut = clone_module.MouseCloneDevice(bus=_ulpi_bus(), store=store)

    class Top(Elaboratable):
        def elaborate(self, platform):
            del platform
            m = Module()
            m.submodules.store = store
            m.submodules.dut = dut
            return m

    return Top(), dut, built


def test_mouse_clone_device_attaches_a_low_speed_clone_as_low_speed(monkeypatch) -> None:
    top, dut, built = _clone(monkeypatch)
    result: dict[str, int] = {}

    async def bench(ctx) -> None:
        # Boot with no device, as on hardware, then a Low Speed one attaches.
        for _ in range(2_000):
            await ctx.tick("usb")
        # The host latches the speed at attach, long before enumeration ends
        # and the clone connects.
        ctx.set(dut.low_speed_only, 1)
        ctx.set(dut.copy_enable, 1)
        for _ in range(16):
            await ctx.tick("usb")
        ctx.set(dut.connect, 1)
        for _ in range(2_000):
            await ctx.tick("usb")
        (usb_device,) = built
        result.update(
            speed=ctx.get(dut.speed),
            xcvr_select=ctx.get(usb_device.utmi.xcvr_select),
            term_select=ctx.get(usb_device.utmi.term_select),
        )

    simulation = Simulator(top)
    simulation.add_clock(1 / 60e6, domain="usb")
    simulation.add_testbench(bench)
    simulation.run()
    assert result == {"speed": USBSpeed.LOW, "xcvr_select": 0b10, "term_select": 1}


# --- The sequencer stays off the PC's bus while disconnected -----------------
#
# Each scenario runs against upstream LUNA too, to show it is a real fault
# there and not one the bench fails to provoke.

_SE0, _FS_J, _FS_K, _LS_J = 0b00, 0b01, 0b10, 0b10
_US = 60  # usb clocks per microsecond
_UPSTREAM_SEQUENCER = luna_compat.USBResetSequencer.__mro__[1]


def _run_sequencer(sequencer_class, script) -> list[tuple[int, int, int]]:
    """Run ``script(ctx, sequencer, step)``. Returns (tx_valid, speed, op_mode)
    for each cycle the script steps with ``record=True``."""
    sequencer = sequencer_class()
    trace: list[tuple[int, int, int]] = []

    async def bench(ctx) -> None:
        ctx.set(sequencer.vbus_connected, 1)

        async def step(cycles: int = 1, *, record: bool = False) -> None:
            for _ in range(cycles):
                await ctx.tick("usb")
                if record:
                    trace.append(
                        (
                            ctx.get(sequencer.tx.valid),
                            ctx.get(sequencer.current_speed),
                            ctx.get(sequencer.operating_mode),
                        )
                    )

        await script(ctx, sequencer, step)

    simulation = Simulator(sequencer)
    simulation.add_clock(1 / 60e6, domain="usb")
    simulation.add_testbench(bench)
    simulation.run()
    return trace


def _drives(trace) -> bool:
    return any(tx_valid for tx_valid, _, _ in trace)


async def _connect_and_reset_into_chirp(ctx, sequencer, step) -> None:
    """Attach at Full Speed, then the PC's bus reset starts the device chirp."""
    ctx.set(sequencer.line_state, _SE0)
    ctx.set(sequencer.disconnect, 1)
    await step(16)
    ctx.set(sequencer.disconnect, 0)
    ctx.set(sequencer.line_state, _FS_J)
    await step(100)
    ctx.set(sequencer.line_state, _SE0)
    for _ in range(20 * _US):
        await step()
        if ctx.get(sequencer.tx.valid):
            return
    raise AssertionError("the bus reset did not start a chirp")


def test_steady_disconnected_se0_never_drives_the_bus() -> None:
    async def script(ctx, sequencer, step) -> None:
        ctx.set(sequencer.disconnect, 1)
        ctx.set(sequencer.line_state, _SE0)
        # Upstream's event timer wraps every 2^18 clocks into HS detection.
        await step(2**18 + 20_000, record=True)

    assert _drives(_run_sequencer(_UPSTREAM_SEQUENCER, script))
    assert not _drives(_run_sequencer(luna_compat.USBResetSequencer, script))


def test_a_detach_during_the_device_chirp_stops_it() -> None:
    async def script(ctx, sequencer, step) -> None:
        await _connect_and_reset_into_chirp(ctx, sequencer, step)
        await step(500 * _US)
        # The target is unplugged half a millisecond into the 2 ms chirp.
        ctx.set(sequencer.disconnect, 1)
        await step(3_000 * _US, record=True)

    assert _drives(_run_sequencer(_UPSTREAM_SEQUENCER, script))
    trace = _run_sequencer(luna_compat.USBResetSequencer, script)
    assert not _drives(trace)
    assert {op_mode for _, _, op_mode in trace} == {UTMIOperatingMode.NON_DRIVING}


def test_a_detach_while_judging_a_high_speed_reset_does_not_chirp() -> None:
    async def script(ctx, sequencer, step) -> None:
        await _connect_and_reset_into_chirp(ctx, sequencer, step)
        while ctx.get(sequencer.tx.valid):
            await step()
        # The PC answers with K/J pairs, and the device goes High Speed.
        for _ in range(3):
            ctx.set(sequencer.line_state, _FS_K)
            await step(10 * _US)
            ctx.set(sequencer.line_state, _FS_J)
            await step(10 * _US)
        ctx.set(sequencer.line_state, _SE0)
        await step(10)
        assert ctx.get(sequencer.current_speed) == USBSpeed.HIGH
        # 3 ms of High Speed SE0 drops it to its reset-or-suspend check, which
        # reads SE0 again after 200 us and starts a new chirp.
        await step(3_000 * _US + 50 * _US)
        ctx.set(sequencer.disconnect, 1)
        await step(3_000 * _US, record=True)

    assert _drives(_run_sequencer(_UPSTREAM_SEQUENCER, script))
    assert not _drives(_run_sequencer(luna_compat.USBResetSequencer, script))


def test_attaching_on_a_lingering_se0_does_not_chirp() -> None:
    # The PHY reports the pull-up's J some clocks after the clone connects. If
    # the sequencer's timer had kept counting the disconnected SE0, it could
    # reach its 5 us bus-reset mark inside that gap and chirp at attach.
    async def script(ctx, sequencer, step) -> None:
        ctx.set(sequencer.line_state, _SE0)
        ctx.set(sequencer.disconnect, 1)
        # As the clone used to: Full Speed only until it connects.
        ctx.set(sequencer.full_speed_only, 1)
        await step(280)
        ctx.set(sequencer.disconnect, 0)
        ctx.set(sequencer.full_speed_only, 0)
        await step(40, record=True)
        ctx.set(sequencer.line_state, _FS_J)
        await step(3_000 * _US, record=True)

    assert _drives(_run_sequencer(_UPSTREAM_SEQUENCER, script))
    assert not _drives(_run_sequencer(luna_compat.USBResetSequencer, script))


def test_a_low_speed_reattach_never_selects_full_speed() -> None:
    async def script(ctx, sequencer, step) -> None:
        ctx.set(sequencer.low_speed_only, 1)
        ctx.set(sequencer.line_state, _SE0)
        ctx.set(sequencer.disconnect, 1)
        await step(16)
        ctx.set(sequencer.disconnect, 0)
        ctx.set(sequencer.line_state, _LS_J)
        await step(200)
        # Unplugged with the pull-up's J still on the line, then plugged back.
        ctx.set(sequencer.disconnect, 1)
        await step(1_000, record=True)
        ctx.set(sequencer.disconnect, 0)
        await step(1_000, record=True)

    upstream = _run_sequencer(_UPSTREAM_SEQUENCER, script)
    assert USBSpeed.FULL in {speed for _, speed, _ in upstream}
    trace = _run_sequencer(luna_compat.USBResetSequencer, script)
    assert {speed for _, speed, _ in trace} == {USBSpeed.LOW}


def test_production_top_clones_at_the_speed_the_host_negotiated() -> None:
    import warnings

    from amaranth.hdl._ast import Assign
    from cynthion.gateware.platform import CynthionPlatformRev1D4

    from hurra_cynthion.gateware import CynthionMouseHostTop

    top = CynthionMouseHostTop()
    with warnings.catch_warnings():
        warnings.simplefilter("ignore")
        m = top.elaborate(CynthionPlatformRev1D4())
    drivers = [
        statement
        for statements in m._statements.values()
        for statement in statements
        if isinstance(statement, Assign) and statement.lhs is top.device.low_speed_only
    ]
    assert len(drivers) == 1
    # The host's latch itself: not inverted, not tied off.
    assert drivers[0].rhs is top.host.low_speed
