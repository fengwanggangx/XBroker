"""Run release binaries with a disposable MySQL and synthetic depth in a private Linux network."""
import datetime
import json
import socket
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import tempfile
import time
from service_integration import Client, Market, one, parse

if __name__ != "__main__":
    raise SystemExit("standalone test")
if {name for _, name in socket.if_nameindex()} != {"lo"} or not __debug__:
    raise RuntimeError("requires unshare -n, loopback only and assertions enabled")
mysql = ["mysql", "--no-defaults", "--socket=" + sys.argv[1], "-uroot", "-N"]
assert subprocess.check_output(mysql + ["-e", "SELECT @@port"], text=True).strip() == "43767"
password = secrets.token_hex(16)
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
        (path / "ini/rules.json").write_text(json.dumps(rules))
    else:
        ini += f"[Broker]\nhost=127.0.0.1\nport=9082\nuser=svc\npassword={password}\n"
    subprocess.run(mysql, input=sql, text=True, check=True)
    (path / "ini/system.ini").write_text(ini)


def start(app, port):
    env = dict(LD_LIBRARY_PATH=f"{base}/{app}/libs/release:/opt/xengine-ai-312/lib64")
    with (root / app / "output").open("a") as log:
        binary = base / app / "exec/release" / (app+".out")
        if app == "XBroker" and len(sys.argv) == 3:
            binary = Path(sys.argv[2]).resolve()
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
    c.ok(8, **identity)
    time.sleep(2)
    return c


def snapshot(c):
    def query(kind, tag):
        return parse(one(parse(one(c.ok(kind, **identity), 41)), tag))
    funds = query(14, 9)
    orders = [parse(x) for x in query(52, 11).get(1, [])]
    trades = [parse(x) for x in query(53, 12).get(1, [])]
    positions = [parse(x) for x in query(51, 10).get(1, [])]
    state = (one(funds, 2), one(funds, 3), one(funds, 4),
             sorted((one(x, 3), one(x, 9), one(x, 13)) for x in orders),
             [(one(x, 2), one(x, 3), one(x, 8), one(x, 9)) for x in trades],
             [(one(x, 2), one(x, 3)) for x in positions])
    print(state)
    return state


try:
    print(root)
    prepare("XBroker", 9082)
    prepare("XEngine", 9081)
    client = connect(True)
    assert snapshot(client)[0] == 10000000
    client.ok(49, **order, client_order_id=201, price=1000)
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
    client.socket.close()
finally:
    try:
        stop()
    finally:
        market.close()
        shutil.rmtree(root)
print("PASS")
