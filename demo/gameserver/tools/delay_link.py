#!/usr/bin/env python3
"""A TCP relay that delivers one direction late (fault scenario
migrate-lagging-link, tools/run_faults.sh):

  delay_link.py LISTEN_PORT TARGET_PORT DELAY_MS

Listens on 127.0.0.1:LISTEN_PORT and relays each connection to
127.0.0.1:TARGET_PORT. Bytes from the side that connected go on at once;
bytes from the target reach it DELAY_MS later, in order: a link that lags,
not one that loses or reorders. When one side closes, the other is closed
after the bytes still in flight to it. SIGTERM or SIGINT: exit 0.
"""
import asyncio
import signal
import socket
import sys
import time


async def relay(reader, writer, delay):
    """Copies reader to writer, each chunk `delay` seconds after it was read."""
    chunks = asyncio.Queue()

    async def read():
        try:
            while True:
                data = await reader.read(65536)
                await chunks.put((time.monotonic() + delay, data))
                if not data:
                    return
        except OSError:
            await chunks.put((time.monotonic(), b""))

    reading = asyncio.create_task(read())
    try:
        while True:
            due, data = await chunks.get()
            if not data:
                break
            wait = due - time.monotonic()
            if wait > 0:
                await asyncio.sleep(wait)
            writer.write(data)
            await writer.drain()
    except OSError:
        pass
    finally:
        reading.cancel()
        writer.close()


async def connection(reader, writer, target_port, delay):
    try:
        target_reader, target_writer = await asyncio.open_connection("127.0.0.1", target_port)
    except OSError:
        writer.close()
        return
    for w in (writer, target_writer):
        w.get_extra_info("socket").setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    await asyncio.gather(relay(reader, target_writer, 0.0), relay(target_reader, writer, delay))


async def main(listen_port, target_port, delay_ms):
    stop = asyncio.Event()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGTERM, signal.SIGINT):
        loop.add_signal_handler(sig, stop.set)
    server = await asyncio.start_server(
        lambda r, w: connection(r, w, target_port, delay_ms / 1000.0), "127.0.0.1", listen_port)
    print(f"delay_link: listening on 127.0.0.1:{listen_port}, relaying to 127.0.0.1:{target_port}, "
          f"bytes back {delay_ms:g} ms late", file=sys.stderr, flush=True)
    await stop.wait()
    server.close()  # open relays end with the loop


if __name__ == "__main__":
    if len(sys.argv) != 4:
        sys.exit("usage: delay_link.py LISTEN_PORT TARGET_PORT DELAY_MS")
    asyncio.run(main(int(sys.argv[1]), int(sys.argv[2]), float(sys.argv[3])))
