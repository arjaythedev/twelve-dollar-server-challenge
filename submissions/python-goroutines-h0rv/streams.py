"""Use TonIO's owned streams directly without another per-connection wrapper."""

import os
import socket
from contextlib import ExitStack, closing
from typing import TYPE_CHECKING

import goroutines as go
import tonio.colored as t
from tonio.colored.net.native import NativeIdlePool as IdlePool
from tonio.colored.net.native import TcpLease as OwnedStream
from tonio.colored.net.native import accept_batch
from tonio.colored.net.owned import OwnedListener

if TYPE_CHECKING:
    from server import Admission


def park(stream: OwnedStream, pool: IdlePool) -> None:
    if not pool.try_park(stream):
        raise RuntimeError("pool exceeded admission budget")


async def accept(listener: OwnedListener, gate: Admission) -> None:
    batch_limit = 1
    while True:
        await gate.room()
        room = min(gate.limit - gate.active, gate.batch - gate.burst, batch_limit)
        if room <= 0:
            continue
        try:
            streams = await accept_batch(listener, room)
        except OSError as exc:
            if exc.errno not in gate.retry_errors:
                raise
            await t.sleep(0.05)
            continue
        adopted = 0
        try:
            for stream in streams:
                await gate.room()
                fallback = gate.try_inline_close(stream)
                if fallback is None:
                    gate.burst += 1
                    stream.close()
                else:
                    gate.submit(stream, *fallback)
                adopted += 1
        finally:
            for stream in streams[adopted:]:
                stream.close()


async def dispatch_idle(gate: Admission, pool: IdlePool) -> None:
    while True:
        streams = await pool.ready(gate.batch)
        adopted = 0
        try:
            for stream in streams:
                adopted += 1
                gate.resume_idle(stream)
        finally:
            for stream in streams[adopted:]:
                stream.close()
                gate.server.connections -= 1
                gate.release()
        await t.sleep(0)


async def listen(gate: Admission, *, listeners: int) -> None:
    address = (os.environ["HOST"], int(os.environ["PORT"]))
    with ExitStack() as stack:
        sockets = []
        for _ in range(listeners):
            listener = stack.enter_context(socket.socket())
            listener.setblocking(False)
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)
            listener.setsockopt(socket.IPPROTO_TCP, socket.TCP_DEFER_ACCEPT, 2)
            await t.spawn_blocking(listener.bind, address)
            sockets.append(listener)
        gate.idle = stack.enter_context(IdlePool(gate.limit))
        async with go.ErrGroup() as group:
            group.go(dispatch_idle(gate, gate.idle))
            for listener in sockets:
                listener.listen(4096)
                owned = stack.enter_context(
                    closing(OwnedListener._from_socket(listener))
                )
                group.go(accept(owned, gate))
