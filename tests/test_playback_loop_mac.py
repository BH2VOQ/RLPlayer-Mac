#!/usr/bin/env python3
"""Verify the real PCM loop endpoint without opening an audio device."""
import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.parse
import urllib.request
import wave


def verify(binary, fixture):
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    root = f"http://127.0.0.1:{port}"
    state = fixture / "state"
    state.mkdir()
    (state / "rlplayer-settings.conf").write_text("backend=null\nrate=src\ndsd=0\n")
    wav = fixture / "loop.wav"
    with wave.open(str(wav), "wb") as file:
        file.setparams((2, 2, 44100, 0, "NONE", "not compressed"))
        file.writeframes(bytes(4 * 44100 * 8))

    def request(path, params=None, post=False, expected=200):
        body = urllib.parse.urlencode(params or {})
        url = root + path + ("?" + body if body and path.endswith("/loop") else "")
        data = (b"" if path.endswith("/loop") else body.encode()) if post else None
        req = urllib.request.Request(url, data, {"Origin": root,
            "Content-Type": "application/x-www-form-urlencoded"})
        try:
            response = urllib.request.urlopen(req, timeout=2)
        except urllib.error.HTTPError as error:
            response = error
        with response:
            assert response.code == expected, (url, response.code, response.read())
            return json.load(response)

    def status_until(predicate, seconds=5):
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            try:
                status = request("/api/status")
                if predicate(status):
                    return status
            except urllib.error.URLError:
                if process.poll() is not None:
                    raise
            time.sleep(.025)
        raise AssertionError("Timed out waiting for playback status")

    env = dict(os.environ, RLPLAYER_STATE_DIR=str(state), RLPLAYER_LIBRARY_DIR=str(fixture))
    with (fixture / "player.log").open("w+") as log:
        process = subprocess.Popen([binary, f"--port={port}", "--no-browser"], env=env, stdout=log, stderr=log)
        try:
            status_until(lambda status: status.get("ok"))
            assert request("/api/play", {"file": str(wav), "backend": "null", "cue_start": 2, "cue_end": 6}, post=True)["ok"]
            status = status_until(lambda status: status.get("loopSession"))
            token = status["loopSession"]
            assert status["outMode"] == "null" and 3.9 <= status["dur"] <= 4.1, status
            assert status["loopCueStart"] == 2 and status["loopCueEnd"] == 6, status
            assert not request("/api/playback/loop", {"id": token, "start": .25, "end": .26},
                               post=True, expected=400)["ok"]
            assert request("/api/playback/loop", {"id": token, "start": .25, "end": .45}, post=True)["ok"]
            status_until(lambda status: 1.45 <= status["pos"] < 1.81)
            status_until(lambda status: .97 <= status["pos"] <= 1.14)
            assert request("/api/playback/loop", {"id": token, "clear": 1}, post=True)["ok"]
            status_until(lambda status: status["pos"] > 1.9)
            assert request("/api/stop", post=True)["ok"]
            status_until(lambda status: not status.get("loopSession"))
            assert not request("/api/playback/loop", {"id": token, "start": .25, "end": .45},
                               post=True, expected=409)["ok"]
            print("PASS PCM loop wraps, clears, uses CUE-relative time and rejects stale sessions")
        except Exception:
            log.seek(0)
            print(log.read()[-6000:], file=sys.stderr)
            raise
        finally:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="rlplayer-loop-test-") as directory:
        verify(str(Path(sys.argv[1]).resolve()), Path(directory))
