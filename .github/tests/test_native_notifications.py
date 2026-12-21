#!/usr/bin/env python3
"""Execute trusted notification steps with synthetic credentials."""

from pathlib import Path
import json
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[2]

WORKFLOW = ROOT / ".github/workflows/update-custom.yml"

CONSUMERS = {
    "notify-tablet-support":
        "Deliver tablet-support notification",
    "approval-ready":
        "Deliver approval-ready notification",
    "validate":
        "Record exact source promotion review evidence",
    "notify":
        "Send Pushover notification",
}

APP_TOKEN = "synthetic-app-token"
USER_KEY = "synthetic-user-key"

UPSTREAM = "a" * 40
PRODUCTION = "b" * 40
CANDIDATE = "c" * 40
CONTROL = "d" * 40
BUNDLE = "e" * 64

RUN_URL = (
    "https://github.com/T4T3Z0R/noctalia"
    "/actions/runs/123456"
)

FAKE_CURL = """
import json
import os
import sys
from pathlib import Path

arguments = sys.argv[1:]

Path(os.environ["CURL_RECORD"]).write_text(
    json.dumps(arguments)
)

sys.stdout.write(os.environ["CURL_RESPONSE"])
sys.exit(int(os.environ["CURL_EXIT"]))
"""


class NativeNotificationTests(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.document = yaml.load(
            WORKFLOW.read_text(),
            Loader=yaml.BaseLoader,
        )

        cls.bash = shutil.which("bash")
        cls.jq = shutil.which("jq")

        if not cls.bash or not cls.jq:
            raise RuntimeError("Bash and jq are required.")

    def run_notification(
        self,
        job,
        *,
        response='{"status": 1}',
        curl_exit=0,
        overrides=None,
    ):
        steps = self.document["jobs"][job]["steps"]

        matches = [
            step for step in steps
            if step.get("name") == CONSUMERS[job]
        ]

        self.assertEqual(len(matches), 1)

        source = matches[0]["run"]

        with tempfile.TemporaryDirectory(
            prefix="native-notification-"
        ) as temporary:
            root = Path(temporary)

            binaries = root / "bin"
            binaries.mkdir()

            curl = binaries / "curl"

            curl.write_text(
                f"#!{sys.executable}\n"
                + FAKE_CURL
            )

            curl.chmod(0o700)

            # Only explicitly permitted external tools.
            # No fallback to the host PATH or real curl.
            (binaries / "jq").symlink_to(self.jq)

            home = root / "home"
            home.mkdir()

            record = root / "curl.json"
            summary = root / "summary.md"

            environment = {
                "PATH": str(binaries),
                "HOME": str(home),
                "LANG": "C",
                "LC_ALL": "C",
                "PUSHOVER_APP_TOKEN": APP_TOKEN,
                "PUSHOVER_USER_KEY": USER_KEY,
                "LATEST_TAG": "v9.8.7",
                "CURRENT_TAG": "v9.8.6",
                "LATEST_SHA": UPSTREAM,
                "CUSTOM_SHA": PRODUCTION,
                "CANDIDATE_SHA": CANDIDATE,
                "BUNDLE_SHA256": BUNDLE,
                "ARTIFACT_ID": "123456",
                "REVIEW_ARTIFACT_ID": "123457",
                "REVIEW_MANIFEST_SHA256": "f" * 64,
                "GITHUB_SHA": CONTROL,
                "GITHUB_STEP_SUMMARY": str(summary),
                "RUN_URL": RUN_URL,
                "TEST_PUSHOVER": "false",
                "CHECK_RESULT": "success",
                "TABLET_NOTIFY_RESULT": "success",
                "MARKER_RESULT": "success",
                "APPROVAL_NOTIFY_RESULT": "success",
                "REBASE_RESULT": "success",
                "VALIDATE_RESULT": "success",
                "PROMOTE_RESULT": "failure",
                "CURL_RECORD": str(record),
                "CURL_RESPONSE": response,
                "CURL_EXIT": str(curl_exit),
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
                    source,
                ],
                cwd=root,
                env=environment,
                capture_output=True,
                text=True,
                timeout=15,
            )

            arguments = (
                json.loads(record.read_text())
                if record.exists()
                else None
            )

            summary_text = (
                summary.read_text()
                if summary.exists()
                else ""
            )

            output = result.stdout + result.stderr

            self.assertNotIn(APP_TOKEN, output)
            self.assertNotIn(USER_KEY, output)
            self.assertNotIn(APP_TOKEN, summary_text)
            self.assertNotIn(USER_KEY, summary_text)

            return result, arguments, summary_text

    def assert_success(self, result):
        self.assertEqual(
            result.returncode,
            0,
            result.stdout + result.stderr,
        )

    def assert_request(self, arguments):
        self.assertIsNotNone(arguments)

        self.assertIn("--fail", arguments)

        self.assertEqual(
            arguments[-1],
            "https://api.pushover.net/1/messages.json",
        )

        fields = {}

        for index, argument in enumerate(arguments):
            if argument == "--form-string":
                name, value = arguments[index + 1].split(
                    "=", 1
                )

                self.assertNotIn(name, fields)

                fields[name] = value

        self.assertEqual(fields["token"], APP_TOKEN)
        self.assertEqual(fields["user"], USER_KEY)
        self.assertEqual(fields["url"], RUN_URL)

        self.assertEqual(
            set(fields),
            {
                "token",
                "user",
                "title",
                "message",
                "url",
                "url_title",
            },
        )

        return fields

    def test_all_notification_success_paths(self):
        for job in (name for name in CONSUMERS if name != "validate"):
            with self.subTest(job=job):
                result, arguments, _ = (
                    self.run_notification(job)
                )

                self.assert_success(result)
                self.assert_request(arguments)

    def test_api_failure_responses(self):
        for job in (name for name in CONSUMERS if name != "validate"):
            for response in (
                '{"status": 0}',
                '{"status": "1"}',
                '{"error": "rejected"}',
                '{"status":',
                '',
            ):
                with self.subTest(
                    job=job,
                    response=response,
                ):
                    result, arguments, _ = (
                        self.run_notification(
                            job,
                            response=response,
                        )
                    )

                    self.assertNotEqual(
                        result.returncode, 0
                    )

                    self.assert_request(arguments)

    def test_transport_failures(self):
        for job in (name for name in CONSUMERS if name != "validate"):
            for curl_exit in (22, 28):
                with self.subTest(
                    job=job,
                    curl_exit=curl_exit,
                ):
                    # Even an apparent success response
                    # cannot override curl failure.
                    result, arguments, _ = (
                        self.run_notification(
                            job,
                            curl_exit=curl_exit,
                        )
                    )

                    self.assertNotEqual(
                        result.returncode, 0
                    )

                    self.assert_request(arguments)

    def test_missing_credentials(self):
        for job in (name for name in CONSUMERS if name != "validate"):
            for credential in (
                "PUSHOVER_APP_TOKEN",
                "PUSHOVER_USER_KEY",
            ):
                with self.subTest(
                    job=job,
                    credential=credential,
                ):
                    result, arguments, _ = (
                        self.run_notification(
                            job,
                            overrides={credential: ""},
                        )
                    )

                    self.assertNotEqual(
                        result.returncode, 0
                    )

                    self.assertIsNone(arguments)

    def test_invalid_release_identity(self):
        for job in (
            "notify-tablet-support",
            "approval-ready",
        ):
            for name, value in (
                ("LATEST_TAG", "v9.8.7-rc1"),
                ("LATEST_TAG", ""),
                ("LATEST_SHA", "not-a-sha"),
                ("LATEST_SHA", "a" * 39),
            ):
                with self.subTest(
                    job=job,
                    field=name,
                    value=value,
                ):
                    result, arguments, _ = (
                        self.run_notification(
                            job,
                            overrides={name: value},
                        )
                    )

                    self.assertNotEqual(
                        result.returncode, 0
                    )

                    self.assertIsNone(arguments)

    def test_invalid_candidate_identity(self):
        for name, value in (
            ("CUSTOM_SHA", ""),
            ("CANDIDATE_SHA", "invalid"),
            ("CANDIDATE_SHA", "c" * 39),
            ("BUNDLE_SHA256", "e" * 63),
            ("ARTIFACT_ID", ""),
            ("ARTIFACT_ID", "0"),
            ("ARTIFACT_ID", "not-a-number"),
            ("REVIEW_ARTIFACT_ID", ""),
            ("REVIEW_ARTIFACT_ID", "0"),
            ("REVIEW_ARTIFACT_ID", "123456"),
            ("REVIEW_ARTIFACT_ID", "invalid"),
            ("REVIEW_MANIFEST_SHA256", ""),
            ("REVIEW_MANIFEST_SHA256", "f" * 63),
        ):
            with self.subTest(field=name, value=value):
                result, arguments, _ = (
                    self.run_notification(
                        "approval-ready",
                        overrides={name: value},
                    )
                )

                self.assertNotEqual(
                    result.returncode, 0
                )

                self.assertIsNone(arguments)

    def test_tablet_notification_identity(self):
        result, arguments, _ = self.run_notification(
            "notify-tablet-support"
        )

        self.assert_success(result)

        fields = self.assert_request(arguments)

        self.assertEqual(
            fields["title"],
            "Noctalia upstream tablet support",
        )

        self.assertIn("v9.8.7", fields["message"])
        self.assertIn(UPSTREAM, fields["message"])

    def test_approval_notification_identity(self):
        result, arguments, _ = self.run_notification("approval-ready")
        review, review_arguments, summary = self.run_notification("validate", overrides={
            "PUSHOVER_APP_TOKEN": "", "PUSHOVER_USER_KEY": "",
        })
        self.assert_success(review)
        self.assertIsNone(review_arguments)

        self.assert_success(result)

        fields = self.assert_request(arguments)

        self.assertEqual(
            fields["title"],
            "Noctalia source approval required",
        )

        self.assertIn(CANDIDATE, fields["message"])
        self.assertIn("v9.8.7", fields["message"])

        for identity in (
            UPSTREAM,
            PRODUCTION,
            CANDIDATE,
            CONTROL,
            BUNDLE,
            "123456",
            "123457",
            "f" * 64,
        ):
            self.assertIn(identity, summary)

    def test_required_review_rejects_invalid_identity_without_notification(self):
        for name, value in (("ARTIFACT_ID", "0"), ("REVIEW_ARTIFACT_ID", "123456"),
                            ("REVIEW_MANIFEST_SHA256", "invalid"), ("CANDIDATE_SHA", "invalid")):
            with self.subTest(name=name):
                result, arguments, summary = self.run_notification("validate", overrides={name: value})
                self.assertNotEqual(result.returncode, 0)
                self.assertIsNone(arguments)
                self.assertEqual(summary, "")

    def test_operational_failure_notifications(self):
        scenarios = (
            (
                {"TEST_PUSHOVER": "true"},
                "Noctalia updater test",
            ),
            (
                {"CHECK_RESULT": "failure"},
                "Noctalia update check FAILED",
            ),
            (
                {"TABLET_NOTIFY_RESULT": "failure"},
                "Noctalia tablet notification FAILED",
            ),
            (
                {"MARKER_RESULT": "failure"},
                "Noctalia marker publication FAILED",
            ),
            (
                {"APPROVAL_NOTIFY_RESULT": "failure", "PROMOTE_RESULT": "success"},
                "Noctalia approval notification FAILED",
            ),
            (
                {"REBASE_RESULT": "failure"},
                "Noctalia custom update FAILED",
            ),
            (
                {"VALIDATE_RESULT": "failure"},
                "Noctalia custom update FAILED",
            ),
            (
                {"PROMOTE_RESULT": "failure"},
                "Noctalia custom update FAILED",
            ),
        )

        for overrides, title in scenarios:
            with self.subTest(overrides=overrides):
                result, arguments, _ = (
                    self.run_notification(
                        "notify",
                        overrides=overrides,
                    )
                )

                self.assert_success(result)

                fields = self.assert_request(arguments)

                self.assertEqual(fields["title"], title)


if __name__ == "__main__":
    unittest.main(verbosity=2)
