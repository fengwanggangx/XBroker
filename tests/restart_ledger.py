"""Run release binaries with a disposable MySQL and synthetic depth in a private Linux network."""
import datetime
import json
import os
import socket
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import tempfile
import time
from service_integration import Client, Market, field, one, parse

if __name__ != "__main__":
    raise SystemExit("standalone test")
if {name for _, name in socket.if_nameindex()} != {"lo"} or not __debug__:
    raise RuntimeError("requires unshare -n, loopback only and assertions enabled")
mysql = ["mysql", "--no-defaults", "--socket=" + sys.argv[1], "-uroot", "-N"]
assert subprocess.check_output(mysql + ["-e", "SELECT @@port"], text=True).strip() == "43767"
password = secrets.token_hex(16)
scenario = os.environ.get("M4_CASE", "ledger")
assert scenario in ("ledger", "loss", "profit", "trailing", "sma", "ema")
base = Path("/root/projects")
root = Path(tempfile.mkdtemp(prefix="ledger-test-"))
market = Market()
procs = {}
identity = dict(broker_id=1, site="default", account="000123")
order = dict(identity, security="600000.SSE", side="buy", order_type="limit",
             price_scale=2, quantity=100)


def prepare(app, port):
    src = base / app / "exec/release"
    path = root / app
    (path / "ini").mkdir(parents=True)
    (path / "sql").mkdir()
    schema = (src / "sql/table_create.sql").read_text()
    (path / "sql/table_create.sql").write_text(schema)
    (path / "sql/table_init.sql").write_text("SELECT 1;")
    global engine_db
    db = app.lower() + secrets.token_hex(4)
    sql = f"""CREATE DATABASE {db};
CREATE USER '{db}'@'127.0.0.1' IDENTIFIED BY '{password}';
GRANT ALL ON {db}.* TO '{db}'@'127.0.0.1';
USE {db};
{schema}
"""
    ini = f"""[System]
tcp_port={port}
http_port=19081
[HQMarket]
host=127.0.0.1
port={market.port}
user=test
password=test
[MySQL]
host=127.0.0.1
port=43767
user={db}
password={password}
database={db}
pool_size=5
"""
    if app == "XBroker":
        salt = "UNHEX(REPEAT('01',16))"
        auth = f"UNHEX(SHA2(CONCAT({salt},'{password}'),256)),{salt}"
        sql += f"""INSERT INTO table_user(user,password_hash,password_salt) VALUES('svc',{auth});
INSERT INTO table_account(broker_id,account,password_hash,password_salt,initial_balance_cents)
VALUES(1,'000123',{auth},10000000);"""
        ini += "[Trade]\nbrokers_path=ini/brokers.json\nrules_path=ini/rules.json\n"
        (path / "ini/brokers.json").write_text(json.dumps([
            dict(id=1, name="Test", adapter="simulated", sites=["default"])]))
        fixture = Path(__file__).with_name("rules.example.json")
        if not fixture.exists():
            fixture = Path(__file__).resolve().parents[1] / "XBroker/counter/rules.example.json"
        rules = json.loads(fixture.read_text())
        now = int(time.time()*1000)
        day = int(datetime.datetime.now().strftime("%Y%m%d"))
        rules["calendar"] = [dict(day=day, open_ms=now-3600000, break_ms=now+3600000,
                                  resume_ms=now+7200000, close_ms=now+10800000)]
        rules["rules"][0]["day"] = day
        if scenario in ("loss", "profit", "trailing"):
            # Compressed sessions exercise the counter's normal T+1 settlement path.
            yesterday = int((datetime.date.today() - datetime.timedelta(days=1)).strftime("%Y%m%d"))
            rules["calendar"][0]["open_ms"] = now + 13000
            rules["calendar"].insert(0, dict(day=yesterday, open_ms=now-3600000,
                break_ms=now+10000, resume_ms=now+11000, close_ms=now+12000))
            rules["rules"].insert(0, dict(rules["rules"][0], day=yesterday))
        (path / "ini/rules.json").write_text(json.dumps(rules))
    else:
        engine_db = db
        ini += f"[Broker]\nhost=127.0.0.1\nport=9082\nuser=svc\npassword={password}\n"
    subprocess.run(mysql, input=sql, text=True, check=True)
    (path / "ini/system.ini").write_text(ini)


def start(app, port):
    env = dict(LD_LIBRARY_PATH=f"{base}/{app}/libs/release:/opt/xengine-ai-312/lib64")
    with (root / app / "output").open("a") as log:
        binary = base / app / "exec/release" / (app+".out")
        index = 2 if app == "XBroker" else 3
        if len(sys.argv) > index:
            binary = Path(sys.argv[index]).resolve()
        proc = subprocess.Popen([binary],
                                cwd=root / app, env=env, stdout=log, stderr=log)
    procs[app] = proc
    for _ in range(100):
        assert proc.poll() is None, (app, proc.returncode)
        try:
            return Client(port)
        except OSError:
            time.sleep(.1)
    raise TimeoutError(app)


def stop():
    failures = []
    for app in ("XEngine", "XBroker"):
        proc = procs.pop(app, None)
        if proc and proc.poll() is None:
            proc.terminate()
            try:
                status = proc.wait(8)
                print(app, "exit", status)
                if status:
                    failures.append((app, status))
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                failures.append((app, "forced exit"))
    assert not failures, failures


def connect(first):
    start("XBroker", 9082).socket.close()
    c = start("XEngine", 9081)
    time.sleep(1)
    if first:
        c.ok(3, user="lab", password=password)
    c.ok(1, user="lab", password=password)
    if first:
        c.ok(65, **identity, password=password)
        assert subprocess.check_output(mysql + [engine_db, "-e",
            "SELECT LENGTH(password) FROM table_account"], text=True).strip() == "0"
    assert one(c.call(8, **identity), 6), "missing password accepted"
    c.ok(8, **identity, password=password)
    time.sleep(2)
    return c


def rows(c, kind, tag):
    reply = parse(one(c.ok(kind, **identity), 41))
    assert one(reply, 2) == 1 and one(reply, 15) == b"000123"
    return [parse(x) for x in parse(one(reply, tag)).get(1, [])]


def pushed(c, kind, tag):
    return [parse(x) for e in c.events if one(e, 1) == kind
            for x in parse(one(e, tag)).get(1, [])]


def snapshot(c):
    def query(kind, tag):
        return parse(one(parse(one(c.ok(kind, **identity), 41)), tag))
    funds = query(14, 9)
    orders = rows(c, 52, 11)
    trades = rows(c, 53, 12)
    positions = rows(c, 51, 10)
    state = (one(funds, 2), one(funds, 3), one(funds, 4),
             sorted((one(x, 3), one(x, 9), one(x, 13)) for x in orders),
             sorted((one(x, 2), one(x, 3), one(x, 8), one(x, 9)) for x in trades),
             [(one(x, 2), one(x, 3)) for x in positions])
    print(state)
    return state


def check_pushes(c, oid, status):
    def trade_key(x):
        return tuple(one(x, i) for i in (2, 3, 4, 6, 7, 8, 9, 12))
    trades = [trade_key(x) for x in rows(c, 53, 12) if one(x, 3) == oid]
    assert len(trades) == 1
    assert [trade_key(x) for x in pushed(c, 56, 37) if one(x, 3) == oid] == trades
    assert any(one(x, 3) == oid and one(x, 9) == status and one(x, 13) == 100
               for x in pushed(c, 55, 36))
    print("matched push", trades)


def reject(c, key, reason, **changes):
    response = c.call(49, **dict(order, client_order_id=key, **changes))
    reply = parse(one(response, 41, b""))
    print("reject", key, one(response, 6), one(reply, 5))
    assert one(response, 6) and one(reply, 4) == 1 and reason in one(reply, 5, b"")


def strategy_config(name, params):
    sub = field(1, "600000") + field(2, "SSE") + field(3, "quote")
    param = b"".join(field(4, field(1, k) + field(2, v)) for k, v in params.items())
    return (field(2, name) + field(3, "M4 " + name) + param
              + field(5, sub) + field(6, 4096) + field(8, 1) + field(9, 1)
              + field(10, "default") + field(11, "000123"))


def breakout(c):
    config = strategy_config("price_breakout", dict(trigger_price="10"))
    added = parse(one(c.ok(20, payload=field(22, config)), 22))
    sid = one(added, 1)
    assert sid and one(added, 12) == 1
    market.quote_price = 990
    c.ok(25, strategy_id=sid)
    assert market.quote_ready.wait(5), "missing quote subscription"
    assert one(c.call(65, **identity, password=password), 6), "active strategy binding changed"
    observer = Client(9081)
    observer.ok(1, user="observer", password=password)
    observer.ok(65, **identity, password=secrets.token_hex(16))
    assert one(observer.call(8, **identity, password=secrets.token_hex(16)), 6) != 0
    for kind in (14, 51, 52, 53, 13):
        denied = observer.call(kind, **identity)
        assert one(denied, 6) and 41 not in denied
    for kind, tag in ((22, 23), (24, 35)):
        assert not parse(one(observer.ok(kind), tag)).get(1)
        assert one(parse(one(parse(one(c.ok(kind), tag)), 1)), 1) == sid
    assert one(observer.call(20, payload=field(22, config)), 6) == 1114
    for kind in (23, 25, 26, 27, 28):
        assert one(observer.call(kind, strategy_id=sid), 6) == 1114
    assert one(observer.call(21, payload=field(22, field(1, sid) + config)), 6) == 1114
    time.sleep(1)
    assert len(rows(c, 52, 11)) == 3
    market.quote_price = 1000
    deadline = time.monotonic() + 6
    while len(rows(c, 53, 12)) == 2:
        if time.monotonic() > deadline:
            raise AssertionError(("breakout timed out", c.ok(24), snapshot(c)))
        time.sleep(.1)
    time.sleep(.5)
    c.ok(27, strategy_id=sid)
    result = snapshot(c)
    assert result[:3] == (9709971, 9709971, 0)
    assert len(result[3]) == 4 and len(result[4]) == 3
    assert result[5] == [(b"600000.SSE", 300)]
    row, = [x for x in rows(c, 52, 11) if one(x, 5) == sid]
    assert one(row, 6) and one(row, 2)
    print("first quote ms", market.first_quote_ms)
    assert market.first_quote_ms[990] < market.first_quote_ms[1000] <= one(row, 17)
    print("strategy, revision, signal, client order, order, time", sid, 1,
          *(one(row, i) for i in (6, 2, 3, 17)))
    check_pushes(c, one(row, 3), 2)
    observer.ok(9)
    assert not any(one(e, 1) in range(54, 59) for e in observer.events)
    assert one(observer.call(66, **identity), 6)
    other = dict(identity, account="123")
    observer.ok(65, **other, password=secrets.token_hex(16))
    observer.ok(66, **other)
    remaining, = parse(one(observer.ok(9), 31))[1]
    assert one(parse(remaining), 3) == b"000123"
    observer.socket.close()
    c.ok(65, **identity)
    assert one(c.call(14, **identity), 6)
    assert one(c.call(8, **identity), 6), "missing password accepted"
    c.ok(8, **identity, password=password)
    assert snapshot(c) == result
    print("PASS saved but unverified: queries, controls, pushes, removal, revalidation")
    return result


def moving_average():
    c = connect(True)
    config = strategy_config("dual_ma_cross", dict(ma_type=scenario, short_window="2",
                                                    long_window="3", bar_period="1m"))
    config += field(5, field(1, "600000") + field(2, "SSE") + field(3, "bar_1m"))
    market.quote_price = 1000
    market.bar_end = int(time.time()*1000) + 2200
    added = parse(one(c.ok(20, payload=field(22, config)), 22))
    sid = one(added, 1)
    assert sid and one(added, 12) == 1
    c.ok(25, strategy_id=sid)
    assert market.quote_ready.wait(4) and market.bar_ready.wait(4) and market.history_ready.wait(4)
    time.sleep(max(0, market.bar_end/1000 - time.time()))
    market.bars.put(market.bar(market.bar_end, 1000, False))
    time.sleep(.5)
    assert not rows(c, 52, 11)
    closed = market.bar(market.bar_end, 1000)
    print(scenario, "bar end, publish request ms", market.bar_end, int(time.time()*1000))
    market.bars.put(closed)
    market.bars.put(closed)
    deadline = time.monotonic() + 6
    while not rows(c, 53, 12):
        if time.monotonic() > deadline:
            raise AssertionError(("MA timeout", c.ok(24), snapshot(c)))
        time.sleep(.1)
    time.sleep(.6)
    c.ok(27, strategy_id=sid)
    final = snapshot(c)
    assert final[:3] == (9899990, 9899990, 0) and final[5] == [(b"600000.SSE", 100)]
    assert len(final[3]) == len(final[4]) == 1
    row, = rows(c, 52, 11)
    assert one(row, 5) == sid and one(row, 6) and one(row, 2)
    assert 0 <= one(row, 17)-market.bar_end <= 5000
    print("strategy, revision, signal, client order, order, time", sid, 1,
          *(one(row, i) for i in (6, 2, 3, 17)))
    check_pushes(c, one(row, 3), 2)
    c.socket.close()
    stop()
    c = connect(False)
    assert snapshot(c) == final
    c.socket.close()


def protective_exit():
    c = connect(True)
    c.ok(49, **order, client_order_id=301, price=1000)
    deadline = time.monotonic() + 6
    while not rows(c, 53, 12):
        assert time.monotonic() < deadline
        time.sleep(.1)
    pos, = rows(c, 51, 10)
    assert (one(pos, 4), one(pos, 6)) == (0, 100)
    deadline = time.monotonic() + 18
    while True:
        pos, = rows(c, 51, 10)
        if one(pos, 4) == 100:
            break
        assert time.monotonic() < deadline, "settlement timeout"
        time.sleep(.2)
    assert one(pos, 6) == 0 and one(pos, 7) == 100010
    print(scenario, "settled available=100 today=0 cost=100010")
    c.socket.close()
    stop()
    c = connect(False)
    assert snapshot(c)[:3] == (9899990, 9899990, 0)
    name = "take_profit_stop_loss"
    params = dict(take_profit_enabled="1", take_profit_mode="price", take_profit_value="11",
                  stop_loss_enabled="1", stop_loss_mode="price", stop_loss_value="9.50")
    prices = [1000, 951, 950] if scenario == "loss" else [1000, 1099, 1100]
    if scenario == "trailing":
        name = "trailing_take_profit"
        params = dict(activation_mode="price", activation_value="10.50", drawdown_value="2")
        prices = [1049, 1050, 1200, 1177, 1176]
    config = strategy_config(name, params)
    added = parse(one(c.ok(20, payload=field(22, config)), 22))
    sid = one(added, 1)
    assert sid and one(added, 12) == 1
    market.quote_ready.clear()
    market.quote_price = prices[0]
    c.ok(25, strategy_id=sid)
    assert market.quote_ready.wait(5)
    for price in prices[:-1]:
        market.depth_price = market.quote_price = price
        time.sleep(.8)
        assert price in market.first_quote_ms and len(rows(c, 52, 11)) == 1
    price = prices[-1]
    market.depth_price = price
    time.sleep(.3)
    market.quote_price = price
    deadline = time.monotonic() + 6
    while len(rows(c, 53, 12)) == 1:
        if time.monotonic() > deadline:
            raise AssertionError(("exit timeout", c.ok(24), snapshot(c)))
        time.sleep(.1)
    time.sleep(.6)
    c.ok(27, strategy_id=sid)
    final = snapshot(c)
    fee = (price + 99) // 100
    balance = 9899990 + price*100 - fee
    assert final[:3] == (balance, balance, 0)
    assert len(final[3]) == len(final[4]) == 2 and not any(q for _, q in final[5])
    sell, = [x for x in rows(c, 52, 11) if one(x, 5) == sid]
    oid = one(sell, 3)
    assert one(sell, 8) == 1 and one(sell, 9) == 2 and one(sell, 13) == 100
    assert one(sell, 6) and one(sell, 2) and one(sell, 17) >= market.first_quote_ms[price]
    assert final[4][-1][1:] == (oid, 100, fee)
    print("quote ms", market.first_quote_ms)
    print("strategy, revision, signal, client order, order, time", sid, 1,
          *(one(sell, i) for i in (6, 2, 3, 17)))
    check_pushes(c, oid, 2)
    c.socket.close()
    stop()
    c = connect(False)
    assert snapshot(c) == final
    c.socket.close()


def ledger():
    client = connect(True)
    assert snapshot(client)[0] == 10000000
    first = client.ok(49, **order, client_order_id=201, price=1000)
    first_id = one(parse(one(parse(one(first, 41)), 8)), 1)
    assert market.subscribed.wait(5)
    time.sleep(1)
    pending = client.ok(49, **order, client_order_id=202, price=900)
    oid = one(parse(one(parse(one(pending, 41)), 8)), 1)
    time.sleep(1)
    before = snapshot(client)
    assert len(before[3]) == 2 and len(before[4]) == 1 and before[2] > 0
    assert before[2] == 90009 and before[1] + before[2] == before[0]
    assert before[4][0][2:] == (100, 10)
    assert before[5] == [(b"600000.SSE", 100)]
    assert before[0] == 10000000 - 100000 - before[4][0][3]
    check_pushes(client, first_id, 2)
    observer = Client(9081)
    try:
        observer.ok(3, user="observer", password=password)
        observer.ok(1, user="observer", password=password)
        for kind in (14, 51, 52, 53):
            denied = observer.call(kind, **identity)
            assert one(denied, 6) and 41 not in denied
        print("unbound user denied funds, positions, orders, trades")
    finally:
        observer.socket.close()
    client.socket.close()
    stop()
    client = connect(False)
    assert snapshot(client) == before
    client.ok(50, **identity, order_id=oid)
    time.sleep(1)
    after = snapshot(client)
    assert after[3] == [(key, 3 if key == oid else state, qty) for key, state, qty in before[3]]
    assert after[3] != before[3]
    assert after[:3] == (before[0], before[0], 0) and after[4:] == before[4:]
    reject(client, 203, b"invalid limit order", price=2001)
    reject(client, 204, b"insufficient funds", price=1000, quantity=10000)
    reject(client, 205, b"insufficient available position", price=1000, side="sell")
    assert snapshot(client) == after

    # Only one crossing depth update. Subsequent 10.00 quotes cannot fill the rest.
    partial = dict(order, client_order_id=206, quantity=200, price=900)
    receipt = client.ok(49, **partial)
    pid = one(parse(one(parse(one(receipt, 41)), 8)), 1)
    market.next_levels.put((900, 100))
    deadline = time.monotonic() + 5
    while not any(one(x, 3) == pid and one(x, 9) == 1 for x in rows(client, 52, 11)):
        assert time.monotonic() < deadline, "partial fill timed out"
        time.sleep(.05)
    duplicate = client.ok(49, **partial)
    assert one(parse(one(parse(one(duplicate, 41)), 8)), 1) == pid
    frozen = snapshot(client)
    assert frozen[:3] == (9809981, 9719972, 90009)
    assert frozen[3] == sorted(after[3] + [(pid, 1, 100)])
    assert len(frozen[4]) == 2 and frozen[4][-1][1:] == (pid, 100, 9)
    assert frozen[5] == [(b"600000.SSE", 200)]
    check_pushes(client, pid, 1)
    client.socket.close()
    stop()
    client = connect(False)
    assert snapshot(client) == frozen
    client.ok(50, **identity, order_id=pid)
    final = snapshot(client)
    assert final[:3] == (9809981, 9809981, 0) and final[4:] == frozen[4:]
    assert final[3] == sorted(after[3] + [(pid, 3, 100)])
    assert any(one(x, 3) == pid and one(x, 9) == 3 for x in pushed(client, 55, 36))
    position, = rows(client, 51, 10)
    assert tuple(one(position, i) for i in (3, 4, 5, 6, 7)) == (200, 0, 0, 200, 190019)
    completed = breakout(client)
    client.socket.close()
    stop()
    client = connect(False)
    assert snapshot(client) == completed
    client.socket.close()
try:
    print(root)
    prepare("XBroker", 9082)
    prepare("XEngine", 9081)
    if scenario == "ledger":
        ledger()
    elif scenario in ("sma", "ema"):
        moving_average()
    else:
        protective_exit()
finally:
    try:
        stop()
    finally:
        market.close()
        shutil.rmtree(root)
print("PASS")
