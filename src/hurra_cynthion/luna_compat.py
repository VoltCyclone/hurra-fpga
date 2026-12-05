"""Local fixes for LUNA bugs that block this design. Kept small and tested.

LUNA 0.2.3 (and its main branch as of 2026-11) has one we need fixed for Low
Speed: ``USBInterpacketTimer`` stores the Low Speed delays (80/260 clocks
receive-to-transmit, 640 clocks transmit-to-receive) but its Low Speed branch
drives the High Speed ones (1/24 and 92). At Low Speed a device would answer
about one bit time after the end of a packet, under the two-bit minimum, and
give up on the host's handshake after 92 clocks, a seventh of a Low Speed bit
budget. Our host engine shares the same timer.

A second blocks presenting a Low Speed clone: ``USBResetSequencer`` applies
``low_speed_only`` only in INITIALIZE (just after reset) and on a bus reset seen
at Low/Full Speed. A clone that boots with no device, so Full Speed, and is then
asked for Low Speed never re-samples it: disconnected, it has no pull-up and
sees SE0, so it never enters the DISCONNECT state that leads back to INITIALIZE.
It would then attach to the PC with the Full Speed pull-up.

The same blind spot lets a disconnected device drive the bus. Its FSM keeps
running on the SE0 it sees with no pull-up: the event timer wraps every 2^18
clocks into High Speed detection and a 2 ms chirp, and a chirp already under
way when the device disconnects runs to the end, as does the High Speed
reset/suspend check. The fixed sequencer is held in reset for as long as the
device is disconnected, so each attach starts from INITIALIZE with the speed
asked for at that moment, with a zeroed timer and nothing transmitting.

``install()`` rebinds both names in the LUNA modules that construct them, so
``USBDevice`` builds the fixed ones. Call it before elaborating any LUNA device.
"""

import functools
import operator

from amaranth import Module, Mux, Signal
from amaranth.hdl import ResetInserter
from luna.gateware.interface.utmi import UTMIOperatingMode
from luna.gateware.usb.usb2 import USBSpeed
from luna.gateware.usb.usb2 import packet as _luna_packet
from luna.gateware.usb.usb2 import reset as _luna_reset

__all__ = ["USBInterpacketTimer", "USBResetSequencer", "install"]


class USBInterpacketTimer(_luna_packet.USBInterpacketTimer):
    """LUNA's timer with the Low Speed branch driving the Low Speed delays."""

    def elaborate(self, platform) -> Module:
        m = Module()

        rx_to_tx_at_min = Signal()
        rx_to_tx_at_max = Signal()
        tx_to_rx_timeout = Signal()

        # As upstream: count from the last start, saturating one past the
        # longest delay so every strobe is a single-cycle equality.
        counter = Signal(range(0, self._counter_max + 2))
        any_start = functools.reduce(
            operator.or_, (interface.start for interface in self._interfaces)
        )
        with m.If(any_start):
            m.d.usb += counter.eq(0)
        with m.Elif(counter < self._counter_max + 1):
            m.d.usb += counter.eq(counter + 1)

        with m.If(self.speed == USBSpeed.HIGH):
            if not self._fs_only:
                m.d.comb += [
                    rx_to_tx_at_min.eq(counter == self._hs_rx_to_tx_delay[0]),
                    rx_to_tx_at_max.eq(counter == self._hs_rx_to_tx_delay[1]),
                    tx_to_rx_timeout.eq(counter == self._hs_tx_to_rx_timeout),
                ]
        with m.Elif(self.speed == USBSpeed.FULL):
            m.d.comb += [
                rx_to_tx_at_min.eq(counter == self._fs_rx_to_tx_delay[0]),
                rx_to_tx_at_max.eq(counter == self._fs_rx_to_tx_delay[1]),
                tx_to_rx_timeout.eq(counter == self._fs_tx_to_rx_timeout),
            ]
        with m.Else():
            if not self._fs_only:
                m.d.comb += [
                    rx_to_tx_at_min.eq(counter == self._ls_rx_to_tx_delay[0]),
                    rx_to_tx_at_max.eq(counter == self._ls_rx_to_tx_delay[1]),
                    tx_to_rx_timeout.eq(counter == self._ls_tx_to_rx_timeout),
                ]

        for interface in self._interfaces:
            m.d.comb += [
                interface.tx_allowed.eq(rx_to_tx_at_min),
                interface.tx_timeout.eq(rx_to_tx_at_max),
                interface.rx_timeout.eq(tx_to_rx_timeout),
            ]
        return m


class USBResetSequencer(_luna_reset.USBResetSequencer):
    """LUNA's reset sequencer, held in reset while the device is disconnected.

    Same ports as upstream; the upstream FSM runs inside, reset on the ``usb``
    domain whenever ``disconnect`` is high.
    """

    def elaborate(self, platform) -> Module:
        m = Module()
        m.submodules.upstream = inner = ResetInserter({"usb": self.disconnect})(
            _luna_reset.USBResetSequencer()
        )
        # On the first connected cycle the upstream FSM is still in
        # INITIALIZE, with its reset speed of Full; it latches low_speed_only
        # on that edge.
        was_disconnected = Signal()
        m.d.usb += was_disconnected.eq(self.disconnect)
        idle_speed = Mux(self.low_speed_only, USBSpeed.LOW, USBSpeed.FULL)

        m.d.comb += [
            inner.low_speed_only.eq(self.low_speed_only),
            inner.full_speed_only.eq(self.full_speed_only),
            inner.bus_busy.eq(self.bus_busy),
            inner.vbus_connected.eq(self.vbus_connected),
            inner.line_state.eq(self.line_state),
            inner.disconnect.eq(self.disconnect),
            self.bus_reset.eq(inner.bus_reset),
            self.suspended.eq(inner.suspended),
            # The speed the next attach will present, so the pull-up and the
            # transceiver are right from its first cycle.
            self.current_speed.eq(
                Mux(self.disconnect | was_disconnected, idle_speed, inner.current_speed)
            ),
            # As upstream's own DISCONNECT state: drive nothing.
            self.operating_mode.eq(
                Mux(self.disconnect, UTMIOperatingMode.NON_DRIVING, inner.operating_mode)
            ),
            self.termination_select.eq(inner.termination_select),
            # The reset lands on the next edge; cover the disconnect's own cycle.
            self.tx.valid.eq(inner.tx.valid & ~self.disconnect),
            self.tx.data.eq(inner.tx.data),
            inner.tx.ready.eq(self.tx.ready),
        ]
        return m


# Every LUNA module that looks the timer up by name and constructs one. The
# token detector in packet.py builds its own: it times the response to an IN
# token, so missing it left every reply to the PC one clock after the token.
_TIMER_MODULES = (
    "luna.gateware.usb.usb2.packet",
    "luna.gateware.usb.usb2.device",
    "luna.gateware.usb.usb2.control",
    "luna.gateware.usb.usb2.request",
)
_RESET_SEQUENCER_MODULES = ("luna.gateware.usb.usb2.device",)


def install() -> None:
    """Make LUNA construct the fixed timer and reset sequencer. Idempotent."""
    import importlib

    for name in _TIMER_MODULES:
        importlib.import_module(name).USBInterpacketTimer = USBInterpacketTimer
    for name in _RESET_SEQUENCER_MODULES:
        importlib.import_module(name).USBResetSequencer = USBResetSequencer
