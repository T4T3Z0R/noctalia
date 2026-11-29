#!/usr/bin/env python3
"""Qualify trusted live authority checks without real credentials."""

from pathlib import Path
import hashlib
import json
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github/workflows"

QUALIFICATION = WORKFLOWS / "qualify-control-authority.yml"
UPDATER = WORKFLOWS / "update-custom.yml"

QUALIFICATION_SHA256 = (
    "d2576cc1def169d36be47041befa02e19"
    "f08231bafa5f715c466d5e91a2ed95c"
)

GUARD = (
    "${{ github.repository == 'T4T3Z0R/noctalia' "
    "&& github.ref == 'refs/heads/main' }}"
)

REPOSITORY_RESPONSE = {
    "total_count": 1,
    "repositories": [
        {"full_name": "T4T3Z0R/noctalia"}
    ],
}

USER_RESPONSE = {
    "id": 116461702,
    "login": "T4T3Z0R",
}

FAKE_COMMAND = """
import json
import os
import sys
from pathlib import Path

Path(os.environ["REQUEST_RECORD"]).write_text(
    json.dumps({
        "command": Path(sys.argv[0]).name,
        "arguments": sys.argv[1:],
        "token": os.environ.get("GH_TOKEN"),
    })
)

sys.stdout.write(os.environ["API_RESPONSE"])
sys.exit(int(os.environ["API_EXIT"]))
"""


def load(path):
    return yaml.load(
        path.read_text(),
        Loader=yaml.BaseLoader,
    )


class NativeControlAuthorityTests(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.document = load(QUALIFICATION)
        cls.updater = load(UPDATER)

        cls.bash = shutil.which("bash")
        cls.jq = shutil.which("jq")

        if not cls.bash or not cls.jq:
            raise RuntimeError("Bash and jq are required.")

    def test_exact_qualification_source(self):
        # The temporary privileged qualification workflow
        # must match the specifically reviewed source.
        self.assertEqual(
            hashlib.sha256(
                QUALIFICATION.read_bytes()
            ).hexdigest(),
            QUALIFICATION_SHA256,
        )

    def test_qualification_authority_contract(self):
        self.assertEqual(
            set(self.document["on"]),
            {"workflow_dispatch"},
        )

        self.assertEqual(
            self.document["permissions"],
            {},
        )

        jobs = self.document["jobs"]

        environments = {
            "notification": "noctalia-notifications",
            "candidate-authority": "noctalia-candidate",
            "promotion-authority":
                "noctalia-source-promotion",
        }

        self.assertEqual(
            set(jobs),
            set(environments),
        )

        for name, environment in environments.items():
            with self.subTest(job=name):
                job = jobs[name]

                self.assertEqual(job["if"], GUARD)
                self.assertEqual(job["permissions"], {})

                self.assertEqual(
                    job["environment"],
                    environment,
                )

                self.assertNotIn(
                    "continue-on-error", job
                )

                for step in job["steps"]:
                    self.assertNotIn(
                        "continue-on-error", step
                    )

        self.assertEqual(
            jobs["promotion-authority"]["needs"],
            ["notification", "candidate-authority"],
        )

        self.assertNotIn(
            "needs", jobs["notification"]
        )

        self.assertNotIn(
            "needs", jobs["candidate-authority"]
        )

        self.assertEqual(
            len(jobs["notification"]["steps"]), 1
        )

        self.assertEqual(
            len(jobs["candidate-authority"]["steps"]), 2
        )

        self.assertEqual(
            len(jobs["promotion-authority"]["steps"]), 1
        )

        actions = [
            step
            for job in jobs.values()
            for step in job["steps"]
            if "uses" in step
        ]

        self.assertEqual(len(actions), 1)

        action = actions[0]

        self.assertEqual(
            action["uses"],
            "actions/create-github-app-token@"
            "29824e69f54612133e76f7eaac726eef6c875baf",
        )

        self.assertEqual(
            action["with"],
            {
                "app-id":
                    "${{ vars.NOCTALIA_CANDIDATE_APP_ID }}",
                "private-key":
                    "${{ secrets.NOCTALIA_CANDIDATE_APP_PRIVATE_KEY }}",
                "owner": "T4T3Z0R",
                "repositories": "noctalia",
                "permission-contents": "write",
                "skip-token-revoke": "false",
            },
        )

    def test_notification_only_dependency_contract(self):
        jobs = self.updater["jobs"]

        self.assertEqual(
            set(jobs),
            {
                "check",
                "notify-tablet-support",
                "upstream-support",
                "rebase-candidate",
                "validate",
                "approval-ready",
                "promote",
                "notify",
            },
        )

        expected_check = (
            GUARD[:-3]
            + " && !(github.event_name == 'workflow_dispatch'"
            + " && inputs.test_pushover == true) }}"
        )

        self.assertEqual(
            jobs["check"]["if"],
            expected_check,
        )

        expected_dependencies = {
            "notify-tablet-support": ["check"],
            "upstream-support": [
                "check", "notify-tablet-support"
            ],
            "rebase-candidate": ["check"],
            "validate": [
                "check", "rebase-candidate"
            ],
            "approval-ready": [
                "check", "rebase-candidate", "validate"
            ],
            "promote": [
                "check", "rebase-candidate",
                "validate", "approval-ready"
            ],
        }

        for name, expected in expected_dependencies.items():
            job = jobs[name]
            needs = job["needs"]

            if isinstance(needs, str):
                needs = [needs]

            self.assertEqual(needs, expected)

            self.assertIsNone(
                re.search(
                    r"\b(always|failure|cancelled)\s*\(",
                    job["if"],
                    re.IGNORECASE,
                )
            )

            self.assertNotIn(
                "continue-on-error", job
            )

        notify = jobs["notify"]

        self.assertEqual(
            set(notify["needs"]),
            set(jobs) - {"notify"},
        )

        self.assertIn("always()", notify["if"])

        self.assertIn(
            "(github.event_name == 'workflow_dispatch'"
            " && inputs.test_pushover == true)",
            notify["if"],
        )

    def execute(
        self,
        job,
        response,
        *,
        exit_code=0,
        overrides=None,
    ):
        steps = self.document["jobs"][job]["steps"]

        scripts = [
            step["run"]
            for step in steps
            if "run" in step
        ]

        self.assertEqual(len(scripts), 1)

        with tempfile.TemporaryDirectory(
            prefix="native-control-authority-"
        ) as temporary:
            root = Path(temporary)

            binaries = root / "bin"
            binaries.mkdir()

            home = root / "home"
            home.mkdir()

            record = root / "request.json"

            for name in ("gh", "curl"):
                executable = binaries / name

                executable.write_text(
                    f"#!{sys.executable}\n"
                    + FAKE_COMMAND
                )

                executable.chmod(0o700)

            (binaries / "jq").symlink_to(self.jq)

            environment = {
                "PATH": str(binaries),
                "HOME": str(home),
                "LANG": "C",
                "LC_ALL": "C",
                "GH_TOKEN": "synthetic-github-token",
                "PUSHOVER_APP_TOKEN": "synthetic-app-token",
                "PUSHOVER_USER_KEY": "synthetic-user-key",
                "RUN_URL":
                    "https://github.com/T4T3Z0R/noctalia"
                    "/actions/runs/123456",
                "APP_ID": "5963190",
                "INSTALLATION_ID": "186736477",
                "REQUEST_RECORD": str(record),
                "API_RESPONSE": response,
                "API_EXIT": str(exit_code),
            }

            environment.update(overrides or {})

            result = subprocess.run(
                [
                    self.bash,
                    "--noprofile",
                    "--norc",
                    "-e",
                    "-o",
                    "pipefail",
                    "-c",
                    scripts[0],
                ],
                cwd=root,
                env=environment,
                capture_output=True,
                text=True,
                timeout=15,
            )

            output = result.stdout + result.stderr

            for secret in (
                "synthetic-github-token",
                "synthetic-app-token",
                "synthetic-user-key",
            ):
                self.assertNotIn(secret, output)

            request = (
                json.loads(record.read_text())
                if record.exists()
                else None
            )

            if request is not None:
                if job == "notification":
                    self.assertEqual(
                        request["command"], "curl"
                    )

                    self.assertEqual(
                        request["arguments"][-1],
                        "https://api.pushover.net/1/messages.json",
                    )
                else:
                    self.assertEqual(
                        request["command"], "gh"
                    )

                    endpoint = (
                        "installation/repositories?per_page=100"
                        if job == "candidate-authority"
                        else "user"
                    )

                    self.assertEqual(
                        request["arguments"],
                        ["api", "--method", "GET", endpoint],
                    )

                    self.assertEqual(
                        request["token"],
                        "synthetic-github-token",
                    )

            return result, request

    def require_success(self, result):
        self.assertEqual(
            result.returncode,
            0,
            result.stdout + result.stderr,
        )

    def test_successful_authority_checks(self):
        cases = {
            "notification": {"status": 1},
            "candidate-authority": REPOSITORY_RESPONSE,
            "promotion-authority": USER_RESPONSE,
        }

        for job, response in cases.items():
            with self.subTest(job=job):
                result, request = self.execute(
                    job, json.dumps(response)
                )

                self.require_success(result)
                self.assertIsNotNone(request)

    def test_notification_rejection(self):
        for response in (
            '{"status": 0}',
            '{"status": "1"}',
            '{"status":',
            "",
        ):
            with self.subTest(response=response):
                result, request = self.execute(
                    "notification", response
                )

                self.assertNotEqual(
                    result.returncode, 0
                )

                self.assertIsNotNone(request)

    def test_incorrect_installation_scope(self):
        cases = (
            {"total_count": 0, "repositories": []},
            {
                "total_count": 1,
                "repositories": [
                    {"full_name": "wrong/repository"}
                ],
            },
            {
                "total_count": 2,
                "repositories": [
                    {"full_name": "T4T3Z0R/noctalia"},
                    {"full_name": "T4T3Z0R/packages"},
                ],
            },
            {
                "total_count": 1,
                "repositories": [],
            },
        )

        for response in cases:
            with self.subTest(response=response):
                result, request = self.execute(
                    "candidate-authority",
                    json.dumps(response),
                )

                self.assertNotEqual(
                    result.returncode, 0
                )

                self.assertIsNotNone(request)

    def test_incorrect_promotion_identity(self):
        for response in (
            {"id": 1, "login": "T4T3Z0R"},
            {"id": 116461702, "login": "wrong-user"},
            {"login": "T4T3Z0R"},
            {},
        ):
            with self.subTest(response=response):
                result, request = self.execute(
                    "promotion-authority",
                    json.dumps(response),
                )

                self.assertNotEqual(
                    result.returncode, 0
                )

                self.assertIsNotNone(request)

    def test_missing_credentials_and_wrong_app_identity(self):
        cases = (
            (
                "notification",
                {"PUSHOVER_APP_TOKEN": ""},
            ),
            (
                "notification",
                {"PUSHOVER_USER_KEY": ""},
            ),
            (
                "candidate-authority",
                {"GH_TOKEN": ""},
            ),
            (
                "candidate-authority",
                {"APP_ID": "1"},
            ),
            (
                "candidate-authority",
                {"INSTALLATION_ID": "1"},
            ),
            (
                "promotion-authority",
                {"GH_TOKEN": ""},
            ),
        )

        for job, overrides in cases:
            with self.subTest(
                job=job, overrides=overrides
            ):
                result, request = self.execute(
                    job,
                    "{}",
                    overrides=overrides,
                )

                self.assertNotEqual(
                    result.returncode, 0
                )

                self.assertIsNone(request)

    def test_api_transport_failures(self):
        cases = {
            "notification": {"status": 1},
            "candidate-authority": REPOSITORY_RESPONSE,
            "promotion-authority": USER_RESPONSE,
        }

        for job, response in cases.items():
            with self.subTest(job=job):
                result, request = self.execute(
                    job,
                    json.dumps(response),
                    exit_code=22,
                )

                self.assertNotEqual(
                    result.returncode, 0
                )

                self.assertIsNotNone(request)


if __name__ == "__main__":
    unittest.main(verbosity=2)
