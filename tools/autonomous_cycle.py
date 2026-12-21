#!/usr/bin/env python3
"""Drive autonomous USB Wi-Fi Drive mode, drain, and file-verification operations."""

# Written with the help of Kimi.

import argparse
import hashlib
import json
import os
import shutil
import time
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path


class DriveError(RuntimeError):
    pass


def emit(action, **fields):
    print(json.dumps({"action": action, **fields}, sort_keys=True), flush=True)


def request(base, method="GET", path="/-control", action=None, data=None, timeout=10):
    body = data
    headers = {}
    if action is not None:
        body = urllib.parse.urlencode({"action": action}).encode("ascii")
        headers["Content-Type"] = "application/x-www-form-urlencoded"
    req = urllib.request.Request(base + path, data=body, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as response:
            return response.read()
    except urllib.error.HTTPError as exc:
        detail = exc.read().decode("utf-8", errors="replace").strip()
        raise DriveError(f"HTTP {exc.code}: {detail}") from exc
    except (urllib.error.URLError, TimeoutError) as exc:
        raise DriveError(f"request failed: {exc}") from exc


def status(base):
    return json.loads(request(base))


def wait_mode(base, mode, timeout=90):
    deadline = time.monotonic() + timeout
    last_error = None
    while time.monotonic() < deadline:
        try:
            state = status(base)
            ready = (state["mode"] == mode and state["storage"]["ready"]
                and not state["restart_pending"] and not state["replug_pending"])
            if ready:
                return state
            last_error = (f"mode={state['mode']} ready={state['storage']['ready']} "
                f"restart={state['restart_pending']} replug={state['replug_pending']}")
        except (DriveError, KeyError, json.JSONDecodeError) as exc:
            last_error = str(exc)
        time.sleep(0.25)
    raise DriveError(f"timed out waiting for {mode} mode: {last_error}")


def require_mode(base, mode):
    state = status(base)
    if state["mode"] != mode or not state["storage"]["ready"]:
        raise DriveError(f"ready {mode} mode is required")
    return state


def change_mode(base, mode):
    timeout = 360 if mode == "network" else 30
    response = request(base, method="POST", action=mode, timeout=timeout)
    state = wait_mode(base, mode)
    emit("mode", mode=mode, response=json.loads(response), firmware=state["firmware"],
        storage=state["storage"])


def check_drained(state):
    metrics = state["metrics"]
    queue = metrics["write_queue"]
    if queue[0] != 0 or queue[3] != 0:
        raise DriveError(f"write queue is not clean: {queue}")
    return queue


def flush(base):
    require_mode(base, "usb")
    response = request(base, method="POST", action="flush", timeout=360)
    state = status(base)
    queue = check_drained(state)
    emit("flush", response=json.loads(response), write_queue=queue,
        usb_write_idle_ms=state["metrics"]["usb_write_idle_ms"])


def wait_host_io(base, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        state = status(base)
        if state["mode"] == "usb" and state["storage"]["ready"]:
            metrics = state["metrics"]
            if metrics["usb_read"][0] > 0 or metrics["usb_write"][0] > 0:
                emit("host-io", usb_read=metrics["usb_read"], usb_write=metrics["usb_write"],
                    firmware=state["firmware"], storage=state["storage"])
                return
        time.sleep(0.25)
    raise DriveError("timed out waiting for USB host storage I/O")


def wait_write_idle(base, idle_ms, samples, timeout, after=None):
    require_mode(base, "usb")
    deadline = time.monotonic() + timeout
    previous_count = None
    stable = 0
    while time.monotonic() < deadline:
        state = status(base)
        metrics = state["metrics"]
        count = metrics["usb_write"][0]
        idle = metrics["usb_write_idle_ms"]
        if after is not None and count <= after:
            previous_count = count
            stable = 0
            time.sleep(1)
            continue
        if count != previous_count:
            stable = 0
            previous_count = count
        elif idle is not None and idle >= idle_ms:
            stable += 1
        else:
            stable = 0
        if stable >= samples:
            emit("write-idle", writes=count, usb_write_idle_ms=idle,
                write_queue=metrics["write_queue"], stable_samples=stable)
            return
        time.sleep(1)
    raise DriveError("timed out waiting for stable write-idle state")


def local_digest(path):
    digest = hashlib.sha256()
    size = 0
    with path.open("rb") as stream:
        while block := stream.read(1024 * 1024):
            digest.update(block)
            size += len(block)
    return size, digest.hexdigest()


def remote_path(local, remote):
    name = remote if remote else local.name
    return "/" + urllib.parse.quote(name.lstrip("/"), safe="/")


def remote_digest(base, path, timeout=120):
    digest = hashlib.sha256()
    size = 0
    try:
        with urllib.request.urlopen(base + path, timeout=timeout) as response:
            while block := response.read(1024 * 1024):
                digest.update(block)
                size += len(block)
    except urllib.error.HTTPError as exc:
        raise DriveError(f"HTTP {exc.code} while reading {path}") from exc
    except (urllib.error.URLError, TimeoutError) as exc:
        raise DriveError(f"download failed: {exc}") from exc
    return size, digest.hexdigest()


def upload(base, local, remote):
    require_mode(base, "network")
    path = remote_path(local, remote)
    size, expected = local_digest(local)
    request(base, method="PUT", path=path, data=local.read_bytes(), timeout=600)
    actual_size, actual = remote_digest(base, path)
    if actual_size != size or actual != expected:
        raise DriveError("upload readback differs")
    emit("upload", remote=path, bytes=size, sha256=actual)


def verify(base, local, remote):
    require_mode(base, "network")
    path = remote_path(local, remote)
    size, expected = local_digest(local)
    actual_size, actual = remote_digest(base, path)
    if actual_size != size or actual != expected:
        raise DriveError(f"readback differs: local {expected}, remote {actual}")
    emit("verify", remote=path, bytes=size, sha256=actual)


def download(base, remote, local):
    require_mode(base, "network")
    path = "/" + urllib.parse.quote(remote.lstrip("/"), safe="/")
    try:
        with urllib.request.urlopen(base + path, timeout=180) as response:
            with local.open("wb") as stream:
                shutil.copyfileobj(response, stream, length=1024 * 1024)
    except (urllib.error.URLError, TimeoutError) as exc:
        raise DriveError(f"download failed: {exc}") from exc
    size, digest = local_digest(local)
    emit("download", remote=path, local=str(local), bytes=size, sha256=digest)


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--url", default=os.environ.get("USB_WIFI_URL", "http://10.1.30.125"))
    commands = parser.add_subparsers(dest="command", required=True)
    commands.add_parser("status")
    wait = commands.add_parser("wait")
    wait.add_argument("mode", choices=("network", "usb"))
    host = commands.add_parser("host-io")
    host.add_argument("--timeout", type=float, default=60)
    mode = commands.add_parser("mode")
    mode.add_argument("mode", choices=("network", "usb"))
    commands.add_parser("flush")
    idle = commands.add_parser("write-idle")
    idle.add_argument("--ms", type=int, default=2000)
    idle.add_argument("--samples", type=int, default=3)
    idle.add_argument("--timeout", type=float, default=90)
    idle.add_argument("--after", type=int, help="wait until WRITE10 count exceeds COUNT")
    for name in ("upload", "verify"):
        command = commands.add_parser(name)
        command.add_argument("local", type=Path)
        command.add_argument("--remote")
    get = commands.add_parser("download")
    get.add_argument("remote")
    get.add_argument("local", type=Path)
    return parser.parse_args()


def main():
    args = parse_args()
    base = args.url.rstrip("/")
    try:
        if args.command == "status":
            emit("status", state=status(base))
        elif args.command == "wait":
            state = wait_mode(base, args.mode)
            emit("wait", mode=args.mode, firmware=state["firmware"], storage=state["storage"])
        elif args.command == "host-io":
            wait_host_io(base, args.timeout)
        elif args.command == "mode":
            change_mode(base, args.mode)
        elif args.command == "flush":
            flush(base)
        elif args.command == "write-idle":
            wait_write_idle(base, args.ms, args.samples, args.timeout, args.after)
        elif args.command == "upload":
            upload(base, args.local, args.remote)
        elif args.command == "verify":
            verify(base, args.local, args.remote)
        elif args.command == "download":
            download(base, args.remote, args.local)
    except (DriveError, OSError, json.JSONDecodeError) as exc:
        raise SystemExit(f"error: {exc}") from exc


if __name__ == "__main__":
    main()
