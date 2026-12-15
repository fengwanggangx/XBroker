"""Read-only HQMarket TCP sample on the XEngine host. Never print credentials."""
import configparser
import datetime
import select
import socket
import sys
import time

from service_integration import one, packet, parse, recv


def sample(seconds=0):
    cfg = configparser.ConfigParser(interpolation=None)
    cfg.read("/root/projects/XEngine/exec/release/ini/system.ini")
    settings = cfg["HQMarket"]
    address = settings["host"], int(settings["port"])
    with socket.create_connection(address, timeout=10) as sock:
        sock.sendall(packet(1, 1, dict(user=settings["user"], password=settings["password"])))
        if one(recv(sock), 6):
            raise RuntimeError("HQMarket authentication failed")
        if seconds:
            stream(sock, seconds)
            return
        requests = [(40, "bar_1m"), (40, "bar_1d"), (43, "bar_1m"),
                    (43, "bar_1d"), (42, "quote")]
        for request_id, (kind, channel) in enumerate(requests, 2):
            now = int(time.time() * 1000)
            span = 900000 if channel == "bar_1m" else 8 * 86400000
            extra = dict(security="600000.SSE", channel=channel,
                         begin_time_ms=now - span, end_time_ms=now)
            sock.sendall(packet(kind, request_id, extra))
            reply = recv(sock)
            while one(reply, 5) != request_id:
                reply = recv(sock)
            print(datetime.datetime.now(), kind, channel, "err", one(reply, 6))
            rows = parse(one(reply, 21, b""))
            bars = rows.get(4, [])
            print("count", len(bars))
            for row in bars[-2:]:
                bar = parse(row)
                print("begin/scale/adj/source/end/completed/version/basis",
                      [one(bar, i) for i in (3, 10, 11, 12, 13, 14, 15, 16)])
            if 3 in rows:
                print("quote exchange_ms", one(parse(one(rows, 3)), 2))


def stream(sock, seconds):
    received = set()
    channels = {"bar_1m": 4, "bar_1d": 5}

    def handle(reply):
        if one(reply, 1) != 47 or 17 not in reply:
            raise RuntimeError("unexpected message")
        bar = parse(one(reply, 17))
        if one(parse(one(bar, 1)), 1) != b"600000" or one(bar, 2) not in channels.values():
            raise RuntimeError("wrong symbol or channel")
        received.add(one(bar, 2))
        now = time.time_ns() // 1000000
        end = one(bar, 13)
        print(datetime.datetime.now(), "push", one(bar, 2), "begin/source/end/completed/version/basis",
              [one(bar, i) for i in (3, 12, 13, 14, 15, 16)],
              "delay_ms", now - end if end else None, flush=True)

    request_id = 1
    for kind in (40, 41):
        for channel, expected in channels.items():
            request_id += 1
            sock.sendall(packet(kind, request_id, dict(security="600000.SSE", channel=channel)))
            reply = recv(sock)
            while one(reply, 5) != request_id:
                handle(reply)
                reply = recv(sock)
            if one(reply, 6) or 13 not in reply:
                raise RuntimeError(f"missing ACK for {kind} {channel}")
            ack = parse(one(parse(one(reply, 13)), 1))
            if one(ack, 2) != expected or not one(ack, 3):
                raise RuntimeError(f"rejected ACK for {kind} {channel}")
            print(datetime.datetime.now(), kind, channel, "ACK", flush=True)
        until = time.monotonic() + (seconds if kind == 40 else 2)
        while select.select([sock], [], [], max(0, until - time.monotonic()))[0]:
            handle(recv(sock))
            if kind == 41:
                raise RuntimeError("received push after unsubscribe")
    if received != set(channels.values()):
        raise RuntimeError(f"missing pushes for {set(channels.values()) - received}")


if __name__ == "__main__":
    sample(int(sys.argv[1]) if len(sys.argv) > 1 else 0)
