from amaranth import Module
from amaranth.sim import Simulator
from luna.gateware.usb.usb2 import USBSpeed
from luna.gateware.usb.usb2.packet import InterpacketTimerInterface

from hurra_cynthion import luna_compat


def _strobe_cycles(timer_class, speed: int) -> dict[str, int]:
    """Clocks from a start pulse to each strobe."""
    m = Module()
    timer = timer_class(domain_clock=60e6, fs_only=False)
    interface = InterpacketTimerInterface()
    timer.add_interface(interface)
    m.submodules.timer = timer
    seen: dict[str, int] = {}

    async def bench(ctx) -> None:
        ctx.set(timer.speed, speed)
        ctx.set(interface.start, 1)
        await ctx.tick("usb")
        ctx.set(interface.start, 0)
        for cycle in range(800):
            for name in ("tx_allowed", "tx_timeout", "rx_timeout"):
                if ctx.get(getattr(interface, name)) and name not in seen:
                    seen[name] = cycle
            await ctx.tick("usb")

    simulation = Simulator(m)
    simulation.add_clock(1 / 60e6, domain="usb")
    simulation.add_testbench(bench)
    simulation.run()
    return seen


def test_low_speed_uses_the_low_speed_delays() -> None:
    # Two LS bit times (80 clocks) before a response, 6.5 (260) at the latest,
    # and 16 (640) before giving up on the other side's answer.
    assert _strobe_cycles(luna_compat.USBInterpacketTimer, USBSpeed.LOW) == {
        "tx_allowed": 80,
        "tx_timeout": 260,
        "rx_timeout": 640,
    }


def test_full_and_high_speed_match_upstream() -> None:
    for speed in (USBSpeed.FULL, USBSpeed.HIGH):
        upstream = luna_compat.USBInterpacketTimer.__bases__[0]
        assert _strobe_cycles(luna_compat.USBInterpacketTimer, speed) == _strobe_cycles(
            upstream, speed
        )


def test_install_makes_luna_build_the_fixed_timer() -> None:
    import luna.gateware.usb.usb2.device as luna_device

    luna_compat.install()
    luna_compat.install()  # idempotent
    assert luna_device.USBInterpacketTimer is luna_compat.USBInterpacketTimer
    assert luna_device.USBResetSequencer is luna_compat.USBResetSequencer


def test_the_clone_answers_an_in_token_after_two_low_speed_bit_times() -> None:
    # The token detector builds its own timer, and every reply to an IN token
    # (report data, NAK, control data and status) is paced by it. Unpatched it
    # answered two clocks after the token at Low Speed.
    from luna.gateware.interface.utmi import UTMIInterface
    from luna.gateware.usb.usb2.packet import USBTokenDetector

    luna_compat.install()
    utmi = UTMIInterface()
    detector = USBTokenDetector(utmi=utmi, domain_clock=60e6, fs_only=False)
    m = Module()
    m.submodules.detector = detector
    seen: dict[str, int] = {}

    async def bench(ctx) -> None:
        ctx.set(detector.speed, USBSpeed.LOW)
        ctx.set(utmi.rx_active, 1)
        await ctx.tick("usb")
        for byte in (0x69, 0x00, 0x10):  # IN, address 0, endpoint 0
            ctx.set(utmi.rx_valid, 1)
            ctx.set(utmi.rx_data, byte)
            await ctx.tick("usb")
            ctx.set(utmi.rx_valid, 0)
            for _ in range(39):
                await ctx.tick("usb")
        ctx.set(utmi.rx_active, 0)
        for cycle in range(400):
            if ctx.get(detector.interface.new_token) and "token" not in seen:
                seen["token"] = cycle
            if ctx.get(detector.interface.ready_for_response) and "ready" not in seen:
                seen["ready"] = cycle
            await ctx.tick("usb")

    simulation = Simulator(m)
    simulation.add_clock(1 / 60e6, domain="usb")
    simulation.add_testbench(bench)
    simulation.run()
    assert "token" in seen
    # Two to 6.5 Low Speed bit times (USB 2.0 7.1.18.1).
    assert 80 <= seen["ready"] <= 260


def test_upstream_still_has_the_bug() -> None:
    # When this fails, LUNA has fixed its Low Speed branch and luna_compat's
    # timer can go.
    upstream = luna_compat.USBInterpacketTimer.__bases__[0]
    assert _strobe_cycles(upstream, USBSpeed.LOW)["tx_allowed"] != 80
