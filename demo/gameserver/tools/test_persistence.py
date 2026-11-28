"""Exercise the write-behind worker against a dedicated Redis instance."""
import pathlib
import select
import socket
import subprocess
import sys
import tempfile
import time


def port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def main():
    server, cli, program, logic = sys.argv[1:]
    database_port = port()
    endpoint = f"127.0.0.1:{database_port}"

    def ctl(*args):
        return subprocess.run([cli, "-h", "127.0.0.1", "-p", str(database_port), "--raw", *args],
                              capture_output=True, text=True, check=True, timeout=4).stdout.strip()

    with tempfile.TemporaryDirectory() as folder:
        root = pathlib.Path(folder)
        with (root / "redis.log").open("w") as log:
            def start():
                redis = subprocess.Popen([server, "--bind", "127.0.0.1", "--port", str(database_port),
                                          "--dir", folder, "--save", "", "--appendonly", "no"], stdout=log, stderr=log)
                try:
                    for _ in range(100):
                        if redis.poll() is not None:
                            raise RuntimeError("test Redis exited")
                        try:
                            if f"process_id:{redis.pid}" in ctl("INFO", "server").splitlines():
                                return redis
                        except subprocess.CalledProcessError:
                            pass
                        time.sleep(0.03)
                    raise RuntimeError("test Redis did not become ready")
                except BaseException:
                    if redis.poll() is None:
                        redis.terminate()
                    redis.wait(timeout=5)
                    raise

            redis = start()
            try:
                ctl("LPUSH", "bad-type", "legacy")
                with subprocess.Popen([program, endpoint], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                      text=True) as probe:
                    try:
                        for step in ("reject-writes", "recover-writes", "stop-store", "restart-store"):
                            if not select.select([probe.stdout], [], [], 12)[0] or probe.stdout.readline().strip() != step:
                                raise RuntimeError("probe failed before " + step)
                            if step == "reject-writes":
                                assert ctl("CONFIG", "SET", "maxmemory", "1") == "OK"
                            elif step == "recover-writes":
                                assert ctl("CONFIG", "SET", "maxmemory", "0") == "OK"
                            elif step == "stop-store":
                                ctl("SHUTDOWN", "SAVE")
                                assert redis.wait(timeout=5) == 0
                            else:
                                redis = start()
                            probe.stdin.write("continue\n")
                            probe.stdin.flush()
                        assert probe.wait(timeout=12) == 0
                        print(probe.stdout.read(), end="")
                    finally:
                        if probe.poll() is None:
                            probe.kill()
                # Startup must preserve an existing alliance when its image cannot be loaded.
                assert ctl("SET", "gs:alliance:1", "old-invalid-image") == "OK"
                result = subprocess.run([logic, "--node", "0", "--nodes", f"127.0.0.1:{port()}",
                                         "--shards", "1", "--redis", endpoint, "--bind", "127.0.0.1"],
                                        capture_output=True, text=True, timeout=6)
                assert result.returncode == 1 and "cannot load alliance 1" in result.stderr
                assert ctl("GET", "gs:alliance:1") == "old-invalid-image"
            finally:
                if redis.poll() is None:
                    redis.terminate()
                redis.wait(timeout=5)


if __name__ == "__main__":
    main()
