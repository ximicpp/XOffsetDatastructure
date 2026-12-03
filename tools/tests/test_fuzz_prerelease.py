"""Release verdict checks with stub runners in a disposable Git checkout."""
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "fuzz_prerelease.sh"

STUB = """\
import json
import os
from pathlib import Path
import sys

name, *args = sys.argv[1:]
out = Path(args[args.index("--out") + 1])
if name == "fuzz_nightly.sh":
    jobs = ["gcc16-diff", "gcc16-replay"]
elif name == "fuzz_outcome_diff.sh":
    jobs = ["outcome-diff"]
elif "--backend" in args:
    jobs = ["libfuzzer-fieldlist"]
else:
    jobs = ["libfuzzer"]
if os.environ.get("INTERRUPT_JOB") in jobs:
    sys.exit(2)
path = out / "needs.json"
data = json.loads(path.read_text()) if path.exists() else {}
data.update({job: {"result": "success"} for job in jobs})
path.write_text(json.dumps(data))
if "--corpus-dir" in args:
    (out / "corpus-option.txt").write_text(args[args.index("--corpus-dir") + 1])
"""


@unittest.skipUnless(os.name == "posix" and shutil.which("bash") and shutil.which("git"),
                     "requires Bash and Git on POSIX")
class FuzzPrereleaseTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.repo = root / "repo"
        self.out = root / "reports"
        tools = self.repo / "tools"
        tools.mkdir(parents=True)
        shutil.copy2(SCRIPT, tools)
        (tools / "stub.py").write_text(STUB)
        for name in ("fuzz_nightly.sh", "fuzz_libfuzzer.sh", "fuzz_outcome_diff.sh"):
            self.executable(tools / name, '#!/bin/sh\nexec "$FIXTURE_PYTHON" tools/stub.py "' + name + '" "$@"\n')
        bins = root / "bin"
        bins.mkdir()
        self.executable(bins / "docker", "#!/bin/sh\nexit 0\n")
        self.env = dict(os.environ, PATH=f"{bins}{os.pathsep}{os.environ['PATH']}",
                        FIXTURE_PYTHON=sys.executable)
        self.env.pop("INTERRUPT_JOB", None)
        self.corpus = root / "a corpus path"
        self.corpus.mkdir()
        for args in (("init", "-q"), ("add", "tools"),
                     ("-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                      "-c", "commit.gpgsign=false", "-c", "core.hooksPath=/dev/null",
                      "commit", "-qm", "Fixture")):
            subprocess.run(["git", *args], cwd=self.repo, check=True, capture_output=True)

    @staticmethod
    def executable(path, script):
        path.write_text(script)
        path.chmod(0o755)

    def run_phase(self, phase, *args, interrupt=""):
        env = dict(self.env, INTERRUPT_JOB=interrupt)
        return subprocess.run(
            ["bash", "tools/fuzz_prerelease.sh", "--out", str(self.out), "--budget", "hour",
             "--phase", phase, *args], cwd=self.repo, env=env, text=True, capture_output=True,
        )

    def current(self, phase):
        directory = self.out / phase
        return directory / (directory / "current").read_text().strip()

    def test_failed_retry_cannot_reuse_previous_success(self):
        result = self.run_phase("all", "--corpus-dir", str(self.corpus))
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        earlier = self.current("libfuzzer")
        self.assertEqual((earlier / "corpus-option.txt").read_text(), str(self.corpus))

        retry = self.run_phase("libfuzzer", "--corpus-dir", str(self.corpus), interrupt="libfuzzer")
        self.assertEqual(retry.returncode, 2, retry.stderr + retry.stdout)
        self.assertNotEqual(earlier, self.current("libfuzzer"))
        self.assertEqual(json.loads((earlier / "needs.json").read_text())["libfuzzer"]["result"], "success")
        verdict = self.run_phase("verdict")
        self.assertEqual(verdict.returncode, 1, verdict.stderr + verdict.stdout)
        self.assertIn("phase libfuzzer exited with status 2", verdict.stdout)
        self.assertIn("libfuzzer: missing", verdict.stdout)

    def test_incomplete_attempt_has_no_verdict_and_keeps_earlier_result(self):
        # Omitting --corpus-dir must also work on the macOS system Bash.
        result = self.run_phase("all")
        self.assertEqual(result.returncode, 0, result.stderr + result.stdout)
        earlier = self.current("client")
        interrupted = earlier.with_name("run.BROKEN")
        interrupted.mkdir()
        (interrupted.parent / "current").write_text(interrupted.name + "\n")
        result = self.run_phase("verdict")
        self.assertEqual(result.returncode, 1, result.stderr + result.stdout)
        self.assertIn("phase client has no completion record", result.stdout)
        self.assertTrue((earlier / "needs.json").is_file())

    def test_first_client_runner_failure_is_propagated(self):
        result = self.run_phase("all", interrupt="libfuzzer-fieldlist")
        self.assertEqual(result.returncode, 1, result.stderr + result.stdout)
        self.assertIn("phase client exited with status 2", result.stdout)
        self.assertIn("outcome-diff: missing", result.stdout)
        self.assertFalse((self.current("client") / "needs.json").exists())


if __name__ == "__main__":
    unittest.main()
