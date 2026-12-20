#!/usr/bin/env python3
"""Regression policy for fork routing and Arch source validation provenance."""
from pathlib import Path
import copy
import os
import subprocess
import tempfile
import re
import unittest

import yaml

WORKFLOWS = Path(__file__).resolve().parents[1] / "workflows"
IMAGE = "docker.io/library/archlinux@sha256:41533ff3bb032b592d715e3b9cb77853bb2135778af096eb618cec6e80eac08c"
UPSTREAM = "noctalia-dev/noctalia"
GUARD = "${{ github.repository == 'noctalia-dev/noctalia' }}"
OPEN_GUARD = "${{ github.repository == 'noctalia-dev/noctalia' && (github.event.issue.state == 'open') }}"
SCRIPT = "actions/github-script@f28e40c7f34bde8b3046d885e986cb6290c5673b"


class Loader(yaml.SafeLoader):
    pass


Loader.yaml_implicit_resolvers = copy.deepcopy(yaml.SafeLoader.yaml_implicit_resolvers)
for key, rules in list(Loader.yaml_implicit_resolvers.items()):
    Loader.yaml_implicit_resolvers[key] = [
        (tag, rule) for tag, rule in rules if tag != "tag:yaml.org,2002:bool"
    ]
Loader.add_implicit_resolver("tag:yaml.org,2002:bool", re.compile(r"^(true|false)$"), list("tf"))


def load(name):
    return yaml.load((WORKFLOWS / name).read_text(), Loader=Loader)


def admitted(condition, repository, issue_state):
    # Interpret only the two exact supported job guards; unknown syntax fails closed.
    if condition == GUARD:
        return repository.lower() == UPSTREAM
    if condition == OPEN_GUARD:
        return repository.lower() == UPSTREAM and issue_state == "open"
    raise ValueError(f"Unexpected job guard: {condition!r}")


class SourceWorkflowIdentity(unittest.TestCase):
    def check_routing(self, job, expected):
        self.assertEqual(job.get("if"), expected)
        for repository in ("T4T3Z0R/noctalia", "other/noctalia", "noctalia-dev/other", UPSTREAM):
            for state in ("open", "closed"):
                with self.subTest(repository=repository, issue_state=state):
                    self.assertEqual(admitted(job["if"], repository, state),
                                     repository == UPSTREAM and (expected == GUARD or state == "open"))
        for invalid in (None, "${{ true }}", expected + " || true"):
            with self.assertRaises(ValueError):
                admitted(invalid, "T4T3Z0R/noctalia", "open")

    def test_issue_writers(self):
        for filename, name, guard in (("close-v4-issues.yml", "close-v4-issue", OPEN_GUARD),
                                       ("label-issue-metadata.yml", "label-issue-metadata", GUARD)):
            with self.subTest(workflow=filename):
                document = load(filename)
                self.assertEqual(document["permissions"], {})
                job = document["jobs"][name]
                self.assertEqual(job["permissions"], {"contents": "read", "issues": "write"})
                self.check_routing(job, guard)
                self.assertEqual([s["uses"] for s in job["steps"] if "uses" in s], [SCRIPT])

    def test_intake_and_cache(self):
        cache = load("cachix.yml")
        for job in cache["jobs"].values():
            self.check_routing(job, GUARD)
        if not (WORKFLOWS / "lint-control-workflows.yml").is_file():
            document = load("project-intake.yml")
            self.assertEqual(document["permissions"], {})
            job = document["jobs"]["intake"]
            self.check_routing(job, GUARD)
            self.assertEqual(set(document["on"]), {"issues", "pull_request_target", "workflow_dispatch"})
            tokens = [s for s in job["steps"] if s.get("uses", "").startswith("actions/create-github-app-token@")]
            self.assertEqual(len(tokens), 1)
            self.assertRegex(tokens[0]["uses"], r"@([0-9a-f]{40})$")
            # Every trigger reaches the same pre-step gate; no token or action is executed here.
            for event in document["on"]:
                with self.subTest(event=event):
                    self.assertFalse(admitted(job["if"], "T4T3Z0R/noctalia", "open"))
                    self.assertTrue(admitted(job["if"], UPSTREAM, "open"))

    def test_manual_source_validation_contract(self):
        workflow = load("build-arch-package.yml")
        self.assertEqual(workflow["on"], {"workflow_dispatch": None})
        steps = workflow["jobs"]["validate-source"]["steps"]
        commands = {step["name"]: step.get("run", "") for step in steps}
        install = commands["Install Arch build dependencies"]
        for tool in ("clang-format", "clang-tidy"):
            self.assertIn(tool + " --version | grep -E 'version 23[.]'", install)
        fmt = commands["Check formatting"]
        self.assertIn("find src lib tests -type f", fmt)
        self.assertIn("clang-format --dry-run -Werror", fmt)
        self.assertIn("set -euo pipefail", fmt)
        self.assertIn("su builduser -c", fmt)
        for command in ("just build", "just test debug --print-errorlogs", "just lint"):
            self.assertIn(command, commands["Build, test, and lint source"])

    def test_manual_formatting_invocation(self):
        # Execute the actual shell step with a synthetic user switch and formatter.
        # No sudo, credentials, network or real compiler are used.
        commands = load("build-arch-package.yml")["jobs"]["validate-source"]["steps"]
        shell = next(step["run"] for step in commands if step.get("name") == "Check formatting")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            tools = root / "bin"
            tools.mkdir()
            for name, source in {
                "su": '#!/usr/bin/env bash\nset -eu\n[[ "$1" == builduser && "$2" == -c && $# == 3 ]]\nexec bash -c "$3"\n',
                "clang-format": '#!/usr/bin/env bash\nset -eu\n[[ "$1" == --dry-run && "$2" == -Werror ]]\nshift 2\nprintf "%s\\n" "$@" >> "$FORMAT_LOG"\nfor file in "$@"; do [[ "$file" != "${REJECT_FILE:-}" ]] || exit 1; done\n',
            }.items():
                tool = tools / name
                tool.write_text(source)
                tool.chmod(0o700)
            expected = {"src/main.cpp", "lib/tablet input.h", "tests/test.cpp"}
            for name in expected | {"lib/ignored.txt"}:
                file = root / name
                file.parent.mkdir(exist_ok=True)
                file.write_text("fixture\n")
            log = root / "formatter.log"
            env = dict(os.environ, PATH=str(tools) + ":" + os.environ["PATH"],
                       GITHUB_WORKSPACE=str(root), FORMAT_LOG=str(log), REJECT_FILE="")
            def run():
                return subprocess.run(["bash", "--noprofile", "--norc", "-c", shell],
                                      cwd=root, env=env, capture_output=True, text=True)
            result = run()
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual(set(log.read_text().splitlines()), expected)
            env["REJECT_FILE"] = "lib/tablet input.h"
            self.assertNotEqual(run().returncode, 0)
            env["REJECT_FILE"] = ""
            (root / "tests/test.cpp").unlink()
            (root / "tests").rmdir()
            self.assertNotEqual(run().returncode, 0)

    def test_control_candidate_contract(self):
        if not (WORKFLOWS / "lint-control-workflows.yml").is_file():
            ci = load("ci.yml")
            steps = ci["jobs"]["format"]["steps"]
            self.assertTrue(any("version 23" in step.get("run", "") for step in steps))
            self.assertTrue(any(step.get("run") == "just format-code-check" for step in steps))
            return
        scripts = WORKFLOWS.parent / "scripts"
        driver = (scripts / "validate-candidate.sh").read_text()
        dockerfile = (scripts / "candidate-validation.Dockerfile").read_text()
        self.assertEqual(dockerfile.splitlines()[0], "FROM " + IMAGE)
        self.assertNotIn("clang22", dockerfile)
        for token in ("find src lib tests", "clang-format", "--dry-run -Werror",
                      "clang-format --version | grep -E", "clang-tidy --version | grep -E",
                      "pacman -Q", "docker image inspect", "just build",
                      "just test debug --print-errorlogs", "just lint", "--network none",
                      "--cap-drop ALL", "--user 20000:20000"):
            self.assertIn(token, driver)
        self.assertEqual(driver.count("version 23[.]"), 2)
        self.assertNotIn("/usr/lib/llvm22", driver)
        self.assertLess(driver.index("pacman -Q"), driver.index("checkout --detach"))
        updater = load("update-custom.yml")["jobs"]
        self.assertIn("validate", updater["promote"]["needs"])
        self.assertIn("rebase-candidate", updater["promote"]["needs"])
        promote_steps = [step.get("name") for step in updater["promote"]["steps"]]
        self.assertLess(promote_steps.index("Independently reconstruct validated candidate"),
                        promote_steps.index("Update custom branch"))
        discovery = updater["check"]["steps"]
        checkout = next(step for step in discovery if step.get("name") == "Checkout control branch")
        self.assertEqual(checkout["with"]["fetch-depth"], 1)
        compare = next(step["run"] for step in discovery if step.get("name") == "Compare releases")
        for token in ("git init --bare", "refs/tags/*:refs/tags/*", "git describe --tags", "merge-base --is-ancestor"):
            self.assertIn(token, compare)

    def test_arch_image_and_checkout(self):
        expected = {"build-arch-package.yml": {"validate-source"},
                    "ci.yml": {"format", "build"}}
        if (WORKFLOWS / "lint-control-workflows.yml").is_file():
            expected["lint-control-workflows.yml"] = {"lint"}
        else:
            expected["ci.yml"].update({"format-docs", "lint"})
        for filename, jobs in expected.items():
            document = load(filename)
            actual = set()
            for name, job in document["jobs"].items():
                container = job.get("container", {})
                if "archlinux" not in str(container):
                    continue
                actual.add(name)
                with self.subTest(workflow=filename, job=name):
                    self.assertEqual(container["image"], IMAGE)
                    self.assertEqual(job.get("permissions", document["permissions"]), {"contents": "read"})
                    checkout = [s for s in job["steps"] if s.get("uses", "").startswith("actions/checkout@")]
                    self.assertEqual(len(checkout), 1)
                    self.assertIs(checkout[0]["with"]["persist-credentials"], False)
                    for step in job["steps"]:
                        if "uses" in step:
                            self.assertRegex(step["uses"], r"@[0-9a-f]{40}$")
                    self.assertTrue(any("pacman -Q" in s.get("run", "") for s in job["steps"]))
            self.assertEqual(actual, jobs)


if __name__ == "__main__":
    unittest.main(verbosity=2)
