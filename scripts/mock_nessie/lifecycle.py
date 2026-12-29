"""Background lifecycle for make nessie-mock / make nessie-mock-stop (Python standard library)."""

import argparse
import json
import os
import secrets
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path
from urllib.error import URLError
from urllib.request import ProxyHandler, Request, build_opener

from .server import MockNessie


ROOT = Path(__file__).resolve().parents[2]
STATE_DIR = ROOT / ".catalogs/nessie_mock"
# test/configs/nessie_mock.json attaches the open port and this warehouse; catalog_specifc/nessie_mock uses both ports
PORT = 19140
AUTH_PORT = 19141
WAREHOUSE = STATE_DIR / "warehouse"


def control(state, command):
    request = Request(
        f"http://127.0.0.1:{state['port']}/__mock/{command}",
        headers={"X-Mock-Token": state["token"]},
        method="POST" if command == "stop" else "GET",
    )
    with build_opener(ProxyHandler({})).open(request, timeout=2) as response:
        return json.load(response)


def serve(state_dir, token):
    state_path = state_dir / "server.json"
    try:
        with MockNessie(PORT, AUTH_PORT, token) as server:
            for signum in (signal.SIGTERM, signal.SIGINT):
                signal.signal(signum, lambda *_: server.stop_requested.set())
            state = {"port": PORT, "auth_port": AUTH_PORT, "token": token, "pid": os.getpid()}
            temporary = state_dir / f"{token}.json"
            temporary.write_text(json.dumps(state))
            temporary.chmod(0o600)
            temporary.replace(state_path)
            print(f"Mock Nessie listening on {PORT} (open) and {AUTH_PORT} (token)", flush=True)
            server.stop_requested.wait()
        if server.errors:
            (state_dir / "server-errors.log").write_text("\n".join(server.errors))
        print(f"Stopped; errors={len(server.errors)}", flush=True)
    finally:
        if state_path.exists() and json.loads(state_path.read_text())["token"] == token:
            state_path.unlink()


def start(state_dir):
    state_dir.mkdir(parents=True, exist_ok=True)
    state_path = state_dir / "server.json"
    if state_path.exists():
        raise RuntimeError("Mock Nessie state already exists; run make nessie-mock-stop first")
    # The model starts empty, so the table files of an earlier run are unreferenced
    shutil.rmtree(WAREHOUSE, ignore_errors=True)
    WAREHOUSE.mkdir(parents=True)
    token = secrets.token_hex(32)
    with (state_dir / "server.log").open("w") as log:
        process = subprocess.Popen(
            [sys.executable, "-m", "scripts.mock_nessie.lifecycle", "serve", "--state-dir", str(state_dir), "--token", token],
            cwd=ROOT,
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
    try:
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if process.poll() is not None:
                raise RuntimeError((state_dir / "server.log").read_text())
            if state_path.exists():
                state = json.loads(state_path.read_text())
                if state["token"] == token:
                    control(state, "status")
                    print(f"Mock Nessie ready at http://127.0.0.1:{PORT}; warehouse: {WAREHOUSE}")
                    return
            time.sleep(0.05)
        raise RuntimeError(f"Mock Nessie startup timed out; see {state_dir / 'server.log'}")
    except BaseException:
        process.terminate()
        try:
            process.wait(timeout=8)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
        raise


def stop(state_dir):
    state_path = state_dir / "server.json"
    if not state_path.exists():
        print("Mock Nessie is not running.")
        return
    state = json.loads(state_path.read_text())
    try:
        status = control(state, "status")
        control(state, "stop")
    except URLError as error:
        if isinstance(error.reason, ConnectionRefusedError):
            state_path.unlink()
            print("Removed stale mock Nessie state; server is no longer listening.")
            return
        raise
    deadline = time.monotonic() + 10
    while state_path.exists() and time.monotonic() < deadline:
        time.sleep(0.05)
    if state_path.exists():
        raise RuntimeError("Mock Nessie shutdown timed out; retained server state for inspection")
    print(f"Mock Nessie stopped; commits={status['commits']}, errors={status['errors']}.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("start", "stop", "serve"))
    parser.add_argument("--state-dir", type=Path, default=STATE_DIR)
    parser.add_argument("--token")
    args = parser.parse_args()
    if args.action == "serve":
        if args.token is None:
            parser.error("serve requires --token")
        serve(args.state_dir.resolve(), args.token)
    else:
        try:
            (start if args.action == "start" else stop)(args.state_dir.resolve())
        except (OSError, ValueError, RuntimeError) as error:
            parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
