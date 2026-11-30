#!/usr/bin/env python3
"""Protect operational control authority boundaries."""

from pathlib import Path
import re
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github/workflows"
UPDATER = WORKFLOWS / "update-custom.yml"

GUARD = (
    "${{ github.repository == 'T4T3Z0R/noctalia' "
    "&& github.ref == 'refs/heads/main' }}"
)


def load(path):
    return yaml.load(
        path.read_text(),
        Loader=yaml.BaseLoader,
    )


class NativeControlAuthorityTests(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        cls.updater = load(UPDATER)

    def test_temporary_qualification_workflow_retired(self):
        for suffix in (".yml", ".yaml"):
            with self.subTest(suffix=suffix):
                path = WORKFLOWS / (
                    "qualify-control-authority" + suffix
                )
                self.assertFalse(path.exists())
                self.assertFalse(path.is_symlink())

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


if __name__ == "__main__":
    unittest.main(verbosity=2)
