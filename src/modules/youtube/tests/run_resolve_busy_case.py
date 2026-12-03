#!/usr/bin/env python3
"""Gate for the list-warm-up / user-play race (issue #226).

Contract under test: the single in-process Innertube resolver serves one key at
a time, and a freshly opened list warms its rows through that same resolver. A
user-initiated play that lands while a warm-up resolve is in flight must still
reach playback — it is queued behind the in-flight attempt and launched when
that attempt finishes (the Player's 4 s watchdog stays the outer cap). It must
NOT surface as a terminal RESOLVE_BUSY ("THIS VIDEO IS UNAVAILABLE").

Two-sided and behavioural: the probe drives the real YouTubeBackend and its
real resolver against the loopback fixture proxy, so "busy" is a genuine
in-flight HTTP request, never a stubbed flag. Cases asserted here:

  1. defer          — user play of a non-queued row during warm-up: no failure
                      signal, playbackUrlReady arrives, exactly one attempt.
                      FAILS on the pre-fix snapshot (terminal RESOLVE_BUSY).
  2. queue-jump     — user play of a row still sitting in the warm queue: it is
                      resolved BEFORE the rows queued ahead of it. The proxy
                      log's Player-request order is the evidence.
                      FAILS on the pre-fix snapshot (silently left in the queue).
  3. spent-key      — a key whose one in-process attempt is spent (cache pair
                      evicted without a retry allowance) stays terminal: one
                      RESOLVE_BUSY per press, zero further resolver attempts and
                      zero further Player requests. Control: must hold on BOTH
                      sides — the loop guard is not weakened by the deferral.

Owns the fixture lifecycle (ephemeral cert + loopback CONNECT/TLS proxy, both
reused from run_contract_case.py). No live network.

  ./run_resolve_busy_case.py --probe <built yt-resolve-busy-probe>
"""
import argparse
import json
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from run_contract_case import die, free_port, make_cert, start_proxy  # noqa: E402

# Comfortably longer than the fixture's visitorData delay and far inside the
# resolver's own 4 s attempt bound, so a slow CI runner cannot turn the busy
# window into a timeout race.
VISITOR_DELAY_MS = 1500

VID_OCCUPY = "busyoccupy1"
VID_USER = "userplay000"
VID_PROMOTE = "userpromot1"
VID_QUEUED = "warmqueued1"


def parse_result(text):
    """Pull the single `result={json}` line out of the probe's stdout."""
    for line in reversed(text.splitlines()):
        if line.startswith("result="):
            try:
                return json.loads(line[len("result="):])
            except json.JSONDecodeError:
                return None
    return None


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--probe", required=True, help="path to yt-resolve-busy-probe")
    p.add_argument("--fixture", default=str(HERE / "fixture_proxy.py"))
    p.add_argument("--visitor-delay-ms", type=int, default=VISITOR_DELAY_MS)
    p.add_argument("--evidence-dir", default=None)
    a = p.parse_args()

    evidence = (Path(a.evidence_dir) if a.evidence_dir
                else Path.cwd() / "yt-resolve-busy-evidence")
    evidence.mkdir(parents=True, exist_ok=True)
    probe_out_path = evidence / "probe-stdout.txt"
    proxy_log = evidence / "proxy.jsonl"
    data_root = tempfile.mkdtemp(prefix="ytbusy-")

    cert, cert_key = make_cert(evidence)
    proxy_log.write_text("", encoding="utf-8")
    probe_rc, probe_text = None, ""
    proxy = None
    try:
        port = None
        for _ in range(5):
            port = free_port()
            proxy = start_proxy(Path(a.fixture), port, cert, cert_key, proxy_log,
                                a.visitor_delay_ms, "vod")
            if proxy is not None:
                break
        if proxy is None:
            die("could not start fixture proxy after 5 port attempts")
        try:
            run = subprocess.run([a.probe, str(port), str(cert), data_root],
                                 capture_output=True, text=True, timeout=90)
            probe_rc = run.returncode
            probe_text = run.stdout + ("\n[stderr]\n" + run.stderr if run.stderr else "")
        except subprocess.TimeoutExpired:
            probe_rc = -1
            probe_text = "probe timed out (90 s)"
        probe_out_path.write_text(probe_text, encoding="utf-8")
        time.sleep(0.3)  # let the proxy flush its final log rows
    finally:
        if proxy is not None:
            proxy.terminate()
            try:
                proxy.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proxy.kill()

    requests = []
    if proxy_log.exists():
        for line in proxy_log.read_text(encoding="utf-8").splitlines():
            try:
                row = json.loads(line)
            except json.JSONDecodeError:
                continue
            if row.get("event") == "request":
                requests.append(row)

    result = parse_result(probe_text)
    gets = [r for r in requests if r["host"] == "www.youtube.com"
            and r["path"] == "/" and r["method"] == "GET"]
    players = [r for r in requests if r["host"] == "www.youtube.com"
               and r["path"].startswith("/youtubei/v1/player")]
    sponsors = [r for r in requests if r["host"] == "sponsor.ajay.app"]
    unexpected = [r for r in requests if r not in gets + players + sponsors]
    order = [r.get("video", "") for r in players]

    print("--- probe ---")
    print(probe_text.strip() or "(no output)")
    print("--- proxy requests ---")
    for r in requests:
        print(f"  {r['method']} {r['host']}{r['path']} video={r.get('video', '')!r}")

    violations = []

    def violate(name, msg):
        violations.append(f"INVARIANT {name} VIOLATED: {msg}")

    if probe_rc != 0:
        violate("probe-run", f"probe exited with code {probe_rc} (expected 0)")
    if result is None:
        violate("probe-output", "probe printed no parseable result= line")
        result = {"ready": {}, "fail": {}, "attempts": {}}

    ready = result.get("ready", {})
    failed = result.get("fail", {})
    attempts = result.get("attempts", {})

    # 1. defer: a user play during the warm-up must not be a terminal failure.
    if result.get("user_sync_failures") != 0 or failed.get(VID_USER, 0) != 0:
        violate("user-play-not-terminal",
                f"user play during list warm-up produced "
                f"{result.get('user_sync_failures')} synchronous failure(s) and "
                f"{failed.get(VID_USER, 0)} total; a resolver that is busy with "
                f"another key must queue the play, not answer RESOLVE_BUSY")
    if ready.get(VID_USER, 0) < 1:
        violate("user-play-reaches-playback",
                f"user play never reached playbackUrlReady "
                f"(ready={ready.get(VID_USER, 0)})")
    if attempts.get(VID_USER, 0) != 1:
        violate("user-play-single-attempt",
                f"user play made {attempts.get(VID_USER, 0)} resolve attempts, expected 1")

    # 2. queue-jump: a user play of a row still in the warm queue goes first.
    if failed.get(VID_PROMOTE, 0) != 0:
        violate("promote-play-not-terminal",
                f"user play of a queued row emitted {failed.get(VID_PROMOTE, 0)} "
                f"failure signal(s)")
    if ready.get(VID_PROMOTE, 0) < 1:
        violate("promote-play-reaches-playback",
                f"user play of a queued row never reached playbackUrlReady")
    expected_order = [VID_OCCUPY, VID_USER, VID_PROMOTE, VID_QUEUED]
    if order[:4] != expected_order:
        violate("queue-jump-order",
                f"the first four Player requests were {order[:4]}, expected "
                f"{expected_order} — the speculative warm chain must yield to the "
                f"play the viewer is waiting on")

    # 3. spent key: terminal per press, never a resolve loop.
    if not result.get("occupy_cached"):
        violate("spent-key-precondition",
                "the occupying video never cached a pair, so the spent-key arm "
                "proved nothing")
    if result.get("occupy_attempts_before_spent") != 1:
        violate("spent-key-precondition",
                f"the occupying video made "
                f"{result.get('occupy_attempts_before_spent')} resolve attempts "
                f"before the spent-key arm, expected 1")
    if result.get("spent_first") != 1:
        violate("spent-key-terminal",
                f"first press on a spent key emitted {result.get('spent_first')} "
                f"failure signal(s), expected exactly 1 (RESOLVE_BUSY)")
    if result.get("spent_settled") != 1:
        violate("spent-key-no-fan-out",
                f"two back-to-back presses on a spent key produced "
                f"{result.get('spent_settled')} resolver attempts, expected 1 — "
                f"the refusal must consume the marker and the follow-up press "
                f"must not fan out into concurrent or repeated attempts")
    if result.get("spent_final") != result.get("spent_settled"):
        violate("spent-key-no-loop",
                f"resolve attempts grew from {result.get('spent_settled')} to "
                f"{result.get('spent_final')} with no user action — the spent "
                f"state must never retry on its own")
    if order.count(VID_OCCUPY) > 2:
        violate("spent-key-no-new-request",
                f"the occupying video issued {order.count(VID_OCCUPY)} Player "
                f"requests, expected at most 2 (initial resolve + one press)")

    # each accepted resolve happens exactly once
    for vid in (VID_USER, VID_PROMOTE, VID_QUEUED):
        if ready.get(vid, 0) != 1:
            violate("single-ready",
                    f"{vid} emitted {ready.get(vid, 0)} playbackUrlReady, expected 1")
    if ready.get(VID_OCCUPY, 0) < 1:
        violate("occupy-ready",
                f"the occupying video never reached playbackUrlReady")

    if len(gets) != 1:
        violate("visitordata-fetch-issued",
                f"expected exactly 1 visitorData GET /, got {len(gets)}")
    if unexpected:
        detail = "; ".join(f"{r['method']} {r['host']}{r['path']}" for r in unexpected)
        violate("no-unexpected-requests",
                f"requests outside the fixture contract: {detail}")

    verdict = "FAIL" if violations else "PASS"
    report = [f"verdict={verdict}",
              f"visitor_delay_ms={a.visitor_delay_ms} player_order={order}",
              f"gets={len(gets)} player_posts={len(players)}",
              ""]
    report += violations if violations else ["all race-gate invariants held"]
    (evidence / "verdict.txt").write_text("\n".join(report) + "\n", encoding="utf-8")

    print(f"--- verdict: {verdict} ---")
    for v in violations:
        print(v, file=sys.stderr)
    if not violations:
        print("all race-gate invariants held")
    print(f"evidence: {evidence}")
    sys.exit(1 if violations else 0)


if __name__ == "__main__":
    main()
