"""Check an A -> B -> A migration while the first source checkpoint cannot be written."""
import json
import os
import pathlib
import subprocess
import sys
import tempfile
import time


def main():
    runner, binaries = sys.argv[1:]

    def ctl(*args):
        return subprocess.check_output([os.environ["REDIS_CLI"], "-h", "127.0.0.1", "-p",
                                        os.environ["REDIS_PORT"], "--raw", *args], text=True, timeout=3).strip()

    with tempfile.TemporaryDirectory() as folder:
        out = pathlib.Path(folder)
        env = dict(os.environ, OUT_DIR=folder, MIGRATIONS="2", RECONNECTS="0")
        with (out / "run.log").open("w") as log, subprocess.Popen(
            ["bash", runner, binaries, "1", "9", "15", "2", "1"], env=env, stdout=log, stderr=log
        ) as demo:
            def wait_for(test, seconds, message):
                end = time.monotonic() + seconds
                while time.monotonic() < end and demo.poll() is None:
                    if test():
                        return
                    time.sleep(0.04)
                raise RuntimeError(message)

            def owns_store():
                location = pathlib.Path(ctl("CONFIG", "GET", "dir").splitlines()[-1]).resolve()
                return location.parent == out.resolve() and location.name.startswith("redis.")

            try:
                bot = out / "bot.log"
                wait_for(lambda: bot.exists() and "1 of 1 bots logged in" in bot.read_text(),
                         18, "bot did not start")
                assert owns_store()
                assert ctl("CONFIG", "SET", "maxmemory", "1") == "OK"
                try:
                    # The first migration is scheduled at 0.9 s, the return at 4.5 s.
                    time.sleep(1.8)
                    assert "retrying unconfirmed saves" in (out / "logic0.log").read_text()
                    assert ctl("GET", "gs:route:100000") == ""
                finally:
                    if owns_store():
                        assert ctl("CONFIG", "SET", "maxmemory", "0") == "OK"
                for owner in ("1", "0"):
                    wait_for(lambda: ctl("GET", "gs:route:100000") == owner, 6, "missing route to " + owner)
                assert demo.wait(timeout=24) == 0
                report = json.loads((out / "report.json").read_text())
                assert report["migrations_completed"] == report["migrations"] == 2
                assert report["verified"] == report["verify_expected"] == 1
                assert report["errors"] == report["timeouts"] == report["apply_failures"] == 0
            except BaseException:
                for path in sorted(out.glob("*.log")):
                    print(path.name, path.read_text()[-2000:], file=sys.stderr)
                raise


if __name__ == "__main__":
    main()
