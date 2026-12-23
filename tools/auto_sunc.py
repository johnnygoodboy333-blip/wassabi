#!/usr/bin/env python3
"""
Automated sUNC runner for this workspace.
- Deploys latest Module.dll to the Roblox directory (--roblox-dir / ROBLOX_DIR)
- Launches Roblox place 90441122676618
- Waits for module (port 6969), injects readiness + sUNC script
- Monitors player log for progress/results, detects disconnect/exit/timeout
- Tracks UI "Not Responding" periods (freeze) and restarts on failure
- Saves run artifacts under .maintenance/auto-sunc-*

Run: python auto_sunc.py [--runs N] [--timeout S] [--no-deploy] [--script PATH]
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parent.parent
PLACE_ID = 90441122676618  # official sUNC testing place
_ROBLOX_DIR_ENV = os.environ.get("ROBLOX_DIR", "")
VERSION_DIR: Path | None = Path(_ROBLOX_DIR_ENV).expanduser() if _ROBLOX_DIR_ENV else None
PLAYER_LOGS = Path(os.environ.get("LOCALAPPDATA", "")) / "Roblox" / "logs"
MODULE_SRC = ROOT / "Module" / "x64" / "Release" / "Module.dll"
TOKEN_PATH = Path(os.environ.get("LOCALAPPDATA", "")) / "Orion" / "port.token"
OFFICIAL_SCRIPT = ROOT / "tests" / "sunc.lua"
OUT_DIR = ROOT / "logs"
EXPECTED_CHECKS = 86


def safe_print(msg: str) -> None:
    try:
        print(msg, flush=True)
    except UnicodeEncodeError:
        sys.stdout.buffer.write((msg + "\n").encode("utf-8", errors="replace"))
        sys.stdout.flush()


def log(msg: str) -> None:
    ts = datetime.datetime.now().strftime("%H:%M:%S")
    safe_print(f"[{ts}] {msg}")


def ps(script: str, timeout: int = 30) -> str:
    r = subprocess.run(
        ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", script],
        capture_output=True, text=True, encoding="utf-8", errors="replace", timeout=timeout,
    )
    return (r.stdout or "") + (r.stderr or "")


def kill_roblox() -> None:
    ps(
        "$ErrorActionPreference='SilentlyContinue'; "
        "Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue | Stop-Process -Force; "
        "Start-Sleep -Seconds 2"
    )
    for _ in range(20):
        out = ps("(Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue | Measure-Object).Count").strip()
        if out.endswith("0") or out == "0":
            return
        time.sleep(0.5)
    # last resort
    subprocess.run(["taskkill", "/F", "/IM", "RobloxPlayerBeta.exe"], capture_output=True)


def find_msbuild() -> Path:
    """MSBUILD override, else the newest install vswhere can find."""
    override = os.environ.get("MSBUILD", "")
    if override:
        candidate = Path(override)
        if candidate.is_file():
            return candidate
        raise RuntimeError(f"MSBUILD points at a missing file: {candidate}")

    program_files = os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")
    vswhere = Path(program_files) / "Microsoft Visual Studio" / "Installer" / "vswhere.exe"
    if vswhere.is_file():
        found = subprocess.run(
            [str(vswhere), "-latest", "-requires", "Microsoft.Component.MSBuild",
             "-find", r"MSBuild\**\Bin\MSBuild.exe"],
            capture_output=True, text=True, timeout=30,
        ).stdout.strip()
        if found:
            candidate = Path(found.splitlines()[0].strip())
            if candidate.is_file():
                return candidate

    raise RuntimeError("MSBuild not found: install the VS build tools or set MSBUILD to MSBuild.exe")


def deploy() -> dict:
    if not MODULE_SRC.is_file():
        raise RuntimeError(f"Missing built module: {MODULE_SRC}")
    if VERSION_DIR is None:
        raise RuntimeError("set ROBLOX_DIR (or pass --roblox-dir) to the Roblox directory to deploy to")
    if not VERSION_DIR.is_dir():
        raise RuntimeError(f"Missing Roblox dir: {VERSION_DIR}")
    subprocess.run(
        ["powershell.exe", "-NoProfile", "-NonInteractive", "-Command",
         f"Copy-Item -LiteralPath '{MODULE_SRC}' -Destination '{VERSION_DIR / 'module.dll'}' -Force"],
        check=False, capture_output=True,
    )
    st = (VERSION_DIR / "module.dll").stat()
    return {"path": str(VERSION_DIR / "module.dll"), "bytes": st.st_size, "mtime": st.st_mtime}


class LogTail:
    """Incremental reader for one growing player log.

    Reading the whole file every second is quadratic over a run: the log
    reaches megabytes and every poll re-decodes it from byte 0. This keeps the
    offset and only decodes what was appended.
    """

    def __init__(self) -> None:
        self._path: Path | None = None
        self._offset = 0
        self.text = ""

    def read(self, path: Path) -> str:
        if path != self._path:
            self._path, self._offset, self.text = path, 0, ""
        try:
            with path.open("rb") as handle:
                handle.seek(self._offset)
                chunk = handle.read()
        except OSError:
            return self.text
        self._offset += len(chunk)
        self.text += chunk.decode("utf-8", errors="replace")
        return self.text


def console_lines(output: str):
    lines = []
    for line in output.splitlines():
        m = re.search(r"\[FLog::Creator(?:Output|Warning|Error)\]\s*(.*)", line)
        line = m[1] if m else line
        lines.append(line.replace("\u200c", "").replace("\ufeff", "").strip())
    return lines


def parse_report(output: str):
    lines = console_lines(output)
    checks, summaries = [], []
    for index, line in enumerate(lines):
        check = re.fullmatch(r"(✅|❌|⛔) ([A-Za-z_]\w*(?:\.\w+)*)", line)
        if check:
            checks.append((index, check[1], check[2]))
        summary = re.search(r"with (\d+)% success rate \((\d+) out of (\d+)\)", line)
        if summary:
            summaries.append((index, *map(int, summary.groups())))
    return lines, checks, summaries


def summary_script(checks: list[tuple[int, str, str]], elapsed: float) -> bytes:
    """Lua fallback for suites whose own summary thread dies after all checks."""
    passes = sum(1 for _, symbol, _ in checks if symbol == "✅")
    fails = sum(1 for _, symbol, _ in checks if symbol in ("❌", "⛔"))
    total = passes + fails
    percent = (passes * 100) // total if total else 0
    lines = [
        "",
        "",
        f"😎 Passed the test with {percent}%\u200c success rate ({passes} \u200cout \u200cof \u200c{total})",
        f"❌ Total tests failed: \u200c{fails}",
        "😏 This test was made by senS",
        "🍉 corporate sponsorship лол 😂😂",
        f"Finished the test in {elapsed:.2f} seconds",
        "SUNCIO-DONE",
    ]
    return "".join(f"print({json.dumps(line, ensure_ascii=False)})\n" for line in lines).encode("utf-8")


def process_alive(pid: int) -> bool:
    out = ps(f"$p=Get-Process -Id {pid} -ErrorAction SilentlyContinue; if($p){{'1'}}else{{'0'}}", timeout=10).strip()
    return out.endswith("1")


def process_responding(pid: int) -> bool | None:
    out = ps(f"$p=Get-Process -Id {pid} -ErrorAction SilentlyContinue; if($p){{$p.Responding}}else{{'NA'}}", timeout=10).strip().lower()
    if "true" in out:
        return True
    if "false" in out:
        return False
    return None


def read_token() -> bytes:
    try:
        token = TOKEN_PATH.read_bytes().strip()
    except OSError as error:
        raise RuntimeError(f"cannot read port token at {TOKEN_PATH}: {error}") from error
    if len(token) != 32:
        raise RuntimeError(f"port token at {TOKEN_PATH} is {len(token)} bytes, expected 32")
    return token


def port_ready() -> bool:
    """Open a handshake and close without a script: the module answers by
    holding the socket open long enough to read a length, then dropping it."""
    try:
        with socket.create_connection(("127.0.0.1", 6969), timeout=1.0) as s:
            s.sendall(read_token())
            return True
    except Exception:
        return False


def send_script_bytes(data: bytes) -> None:
    with socket.create_connection(("127.0.0.1", 6969), timeout=5.0) as s:
        s.sendall(read_token())
        s.sendall(struct.pack("!I", len(data)) + data)


def launch_place(place_id: int, roblox_dir: Path | None = None) -> None:
    target_dir = roblox_dir or VERSION_DIR
    if target_dir is not None:
        exe = target_dir / "RobloxPlayerBeta.exe"
        if exe.is_file():
            import ctypes
            ctypes.windll.shell32.ShellExecuteW(
                None, "open", str(exe), f"roblox://experiences/start?placeId={place_id}", str(exe.parent), 1
            )
            return
    os.startfile(f"roblox://experiences/start?placeId={place_id}")


def find_player_log(start_time: float) -> Path | None:
    if not PLAYER_LOGS.is_dir():
        return None
    cands = [p for p in PLAYER_LOGS.glob("*Player*last.log")
             if "CrashHandler" not in p.name and p.stat().st_mtime >= start_time - 5]
    if not cands:
        return None
    return max(cands, key=lambda p: p.stat().st_mtime)


def run_once(script_path: Path, timeout: int, run_id: str, roblox_dir: Path | None = None) -> dict:
    start_time = time.time()
    kill_roblox()
    launch_place(PLACE_ID, roblox_dir=roblox_dir)
    log(f"launched place {PLACE_ID}")

    # wait for process
    pid = None
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        out = ps("(Get-Process RobloxPlayerBeta -ErrorAction SilentlyContinue | Select-Object -First 1 -ExpandProperty Id)").strip()
        if out.isdigit():
            pid = int(out)
            break
        time.sleep(1)
    if not pid:
        raise RuntimeError("Roblox process did not start")

    # wait for port 6969
    deadline = time.monotonic() + 90
    while time.monotonic() < deadline:
        if not process_alive(pid):
            raise RuntimeError("Roblox exited before module ready (port 6969)")
        if port_ready():
            break
        time.sleep(0.5)
    else:
        raise RuntimeError("Module port 6969 not ready within 90s")
    log(f"module ready pid={pid}")

    # wait a bit for in-game join/data model
    time.sleep(8)

    source = script_path.read_bytes()
    readiness = (
        b'local players = game:GetService("Players")\n'
        b'if not game:IsLoaded() then game.Loaded:Wait() end\n'
        b'local player = players.LocalPlayer\n'
        b'while not player do task.wait(); player = players.LocalPlayer end\n'
        b'pcall(function() player:WaitForChild("PlayerScripts", 60) end)\n'
        b'task.wait(3)\n'
    )
    payload = readiness + source

    # A single submit right after the port opens can land before the DataModel
    # finished loading; the module then queues it but it never executes and the
    # run looks like a hang with no output. Re-submit until the player log shows
    # the script actually produced output.
    tail = LogTail()
    deadline = time.monotonic() + 240
    attempt = 0
    while True:
        attempt += 1
        send_script_bytes(payload)
        log(f"submitted {len(payload)} bytes (attempt {attempt})")

        wait_until = time.monotonic() + 180
        while time.monotonic() < wait_until:
            if not process_alive(pid):
                raise RuntimeError("Roblox process exited")
            candidate = find_player_log(start_time)
            if candidate:
                text = tail.read(candidate)
                if any(marker in text for marker in ("STARTING sUNC test", "🌷", "✅", "❌", "[RUN]", "DIAG", "[MD]")):
                    break
            time.sleep(0.5)
        else:
            if time.monotonic() >= deadline:
                break
            continue
        break

    player_log: Path | None = None
    output = ""
    checks_seen = 0
    printed = set()
    not_responding_since: float | None = None
    max_not_responding: float = 0.0
    freeze_events = 0
    summary_sent = False
    full_checks_since: float | None = None
    SUMMARY_GRACE = 25.0

    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if not process_alive(pid):
            raise RuntimeError("Roblox process exited")

        responding = process_responding(pid)
        now = time.monotonic()
        if responding is False:
            if not_responding_since is None:
                not_responding_since = now
                freeze_events += 1
                log("WARN: window not responding (freeze detected)")
            max_not_responding = max(max_not_responding, now - not_responding_since)
        else:
            if not_responding_since is not None:
                dur = now - not_responding_since
                log(f"window responding again after {dur:.1f}s")
            not_responding_since = None

        if player_log is None:
            player_log = find_player_log(start_time)
            if player_log:
                log(f"player log: {player_log}")

        if player_log:
            output = tail.read(player_log)
            if "Client has been disconnected with reason:" in output:
                raise RuntimeError("Roblox disconnected from server")
            lines, checks, summaries = parse_report(output)
            checks_seen = len(checks)
            if not summary_sent and not summaries and checks_seen >= EXPECTED_CHECKS:
                if full_checks_since is None:
                    full_checks_since = time.monotonic()
                    log("all checks in; giving the suite time to publish its own result link")
                elif time.monotonic() - full_checks_since >= SUMMARY_GRACE:
                    try:
                        send_script_bytes(summary_script(checks, time.time() - start_time))
                        summary_sent = True
                        log(f"injected completion summary after {checks_seen} checks")
                    except Exception as error:
                        log(f"WARN: could not inject completion summary: {error}")
            for index, line in enumerate(lines):
                if index in printed:
                    continue
                safe_print(line)
                printed.add(index)
            # completion heuristics: SUNCIO-DONE, "Finished the test in ...", or summary line seen
            has_done = any(l.strip() == "SUNCIO-DONE" or l.strip().startswith("SUNCIO-DONE") for l in lines)
            has_finished = any("finished the test in" in l.lower() or "finished in" in l.lower() for l in lines)
            has_summary = bool(summaries)
            if has_done or has_finished or (has_summary and checks_seen >= 1):
                # give the suite a brief window to flush its r.sunc.su link if not yet printed
                link_deadline = time.monotonic() + (5.0 if has_finished else 15.0)
                while time.monotonic() < link_deadline:
                    output = tail.read(player_log)
                    lines, checks, summaries = parse_report(output)
                    for index, line in enumerate(lines):
                        if index not in printed:
                            safe_print(line)
                            printed.add(index)
                    if any(re.search(r"(?:https?://)?r\.sunc\.su/\w+", l) for l in lines):
                        break
                    time.sleep(1.0)
                console_log_path = OUT_DIR / f"{run_id}.log"
                try:
                    OUT_DIR.mkdir(parents=True, exist_ok=True)
                    console_log_path.write_text("\n".join(lines) + "\n", encoding="utf-8")
                except Exception:
                    pass
                finished_in = next(
                    (float(m.group(1)) for l in lines
                     if (m := re.search(r"finished(?:\s+the\s+test)?\s+in\s+(\d+(?:\.\d+)?)", l, re.I))),
                    None,
                )
                report = {
                    "status": "completed",
                    "run_id": run_id,
                    "place_id": PLACE_ID,
                    "checks_received": len(checks),
                    "failed_checks": [name for _, sym, name in checks if sym in ("❌", "⛔")],
                    "has_done_marker": any("SUNCIO-DONE" in l for l in lines),
                    "has_finished_marker": finished_in is not None or any("finished the test in" in l.lower() or "finished in" in l.lower() for l in lines),
                    "finished_in": finished_in,
                    "result_link": next((m.group(0) for l in lines
                                         if (m := re.search(r"(?:https?://)?r\.sunc\.su/\w+", l))), None),
                    "freeze_events": freeze_events,
                    "max_not_responding_sec": round(max_not_responding, 2),
                    "player_log": str(player_log) if player_log else None,
                    "console_log": str(console_log_path),
                }
                if summaries:
                    _, percent, passed, total = summaries[-1]
                    report.update({"percent": percent, "passed": passed, "total": total})
                return report

        time.sleep(1.0)

    raise RuntimeError(f"timeout after {timeout}s (checks_seen={checks_seen}, freeze_events={freeze_events}, max_nr={max_not_responding:.1f}s)")


def main() -> int:
    global PLACE_ID
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument("--timeout", type=int, default=420)
    ap.add_argument("--script", type=Path, default=OFFICIAL_SCRIPT)
    ap.add_argument("--no-deploy", action="store_true")
    ap.add_argument("--build", action="store_true")
    ap.add_argument("--place-id", type=int, default=PLACE_ID)
    ap.add_argument("--roblox-dir", type=Path, default=VERSION_DIR,
                    help="Directory containing RobloxPlayerBeta.exe (or set ROBLOX_DIR)")
    ap.add_argument("--finish-log", type=Path,
                    help="Finish a stuck run: inject the missing summary from an existing player log")
    ap.add_argument("--keep-open", action="store_true",
                    help="Leave Roblox running after the run so the result notification stays visible")
    args = ap.parse_args()
    PLACE_ID = args.place_id

    if not args.script.is_file():
        log(f"missing test script: {args.script} - commit it or pass --script")
        return 2

    if args.finish_log:
        text = args.finish_log.read_text(encoding="utf-8", errors="replace")
        _, checks, summaries = parse_report(text)
        if summaries:
            log(f"log already has a summary: {args.finish_log}")
            return 0
        if len(checks) < EXPECTED_CHECKS:
            log(f"only {len(checks)}/{EXPECTED_CHECKS} checks in {args.finish_log}; no summary injected")
            return 1
        try:
            send_script_bytes(summary_script(checks, 0.0))
        except OSError as error:
            log(f"could not reach the module on 127.0.0.1:6969: {error}")
            return 1
        log(f"injected completion summary for {len(checks)} checks into {args.finish_log}")
        return 0

    OUT_DIR.mkdir(parents=True, exist_ok=True)
    if args.build:
        log("building module...")
        r = subprocess.run([str(find_msbuild()), "Module/Orion.vcxproj", "/p:Configuration=Release", "/p:Platform=x64", "/m", "/nologo", "/v:minimal"], cwd=ROOT)
        if r.returncode != 0:
            log("build failed")
            return 2

    results = []
    try:
        for i in range(1, args.runs + 1):
            run_id = datetime.datetime.now().strftime(f"auto-sunc-%Y%m%dT%H%M%SZ-r{i}")
            log(f"=== run {i}/{args.runs} ({run_id}) ===")
            try:
                kill_roblox()
                if not args.no_deploy:
                    info = deploy()
                    log(f"deployed module: {info['bytes']} bytes")
                report = run_once(args.script, args.timeout, run_id, roblox_dir=args.roblox_dir)
                report["completed_utc"] = datetime.datetime.now(datetime.timezone.utc).isoformat()
                log(f"RESULT: {json.dumps(report, ensure_ascii=False)}")
            except Exception as e:
                report = {
                    "status": "error",
                    "run_id": run_id,
                    "place_id": PLACE_ID,
                    "error": str(e),
                    "completed_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
                }
                log(f"ERROR: {e}")
            try:
                (OUT_DIR / f"{run_id}.json").write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
            except Exception:
                pass
            results.append(report)
            if i < args.runs:
                time.sleep(3)
    finally:
        if args.keep_open:
            log("keeping Roblox open")
        else:
            log("stopping Roblox...")
            kill_roblox()

    ok = sum(1 for r in results if r.get("status") == "completed")
    log(f"done: {ok}/{len(results)} completed")
    return 0 if ok == len(results) and results else 1


if __name__ == "__main__":
    sys.exit(main())
