#!/usr/bin/env python3
"""Regression coverage for trusted control workflow credentials."""

from pathlib import Path
import copy
import re
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[2]
WORKFLOWS = ROOT / ".github/workflows"


class WorkflowLoader(yaml.SafeLoader):
    """Avoid permissive YAML 1.1 boolean aliases."""

    def construct_mapping(self, node, deep=False):
        keys = set()

        for key_node, _ in node.value:
            key = self.construct_object(key_node, deep=False)

            if key in keys:
                raise ValueError(f"Duplicate YAML mapping key: {key}")

            keys.add(key)

        return super().construct_mapping(node, deep=deep)



WorkflowLoader.yaml_implicit_resolvers = copy.deepcopy(
    yaml.SafeLoader.yaml_implicit_resolvers
)

for character, resolvers in list(
    WorkflowLoader.yaml_implicit_resolvers.items()
):
    WorkflowLoader.yaml_implicit_resolvers[character] = [
        (tag, pattern)
        for tag, pattern in resolvers
        if tag != "tag:yaml.org,2002:bool"
    ]

WorkflowLoader.add_implicit_resolver(
    "tag:yaml.org,2002:bool",
    re.compile(r"^(?:true|false)$"),
    list("tf"),
)


def load_workflow(source):
    return yaml.load(source, Loader=WorkflowLoader)


def checkout_steps(document):
    for job_name, job in document["jobs"].items():
        for step in job.get("steps", []):
            uses = step.get("uses", "")

            if uses.lower().startswith("actions/checkout@"):
                yield job_name, job, step


def checkout_policy(step):
    inputs = step.get("with")

    if not isinstance(inputs, dict):
        raise ValueError("Checkout inputs missing or invalid.")

    value = inputs.get("persist-credentials")

    if type(value) is not bool:
        raise ValueError(
            "Checkout persistence must be explicitly boolean."
        )

    return value


def find_step(job, name):
    matches = [
        step for step in job["steps"]
        if step.get("name") == name
    ]

    if len(matches) != 1:
        raise ValueError(f"Expected exactly one step: {name}")

    return matches[0]


class CredentialPolicyTests(unittest.TestCase):

    def test_boolean_policy(self):
        for literal in (
            "no",
            "off",
            "0",
            "null",
            '"false"',
            "'false'",
            "${{ false }}",
        ):
            with self.subTest(literal=literal):
                step = load_workflow(
                    "with:\n"
                    f"  persist-credentials: {literal}\n"
                )

                with self.assertRaises(ValueError):
                    checkout_policy(step)

        for step in (
            {},
            {"with": {}},
            {"with": None},
            {"with": "invalid"},
        ):
            with self.subTest(step=step):
                with self.assertRaises(ValueError):
                    checkout_policy(step)

        self.assertIs(
            checkout_policy(load_workflow(
                "with:\n  persist-credentials: false\n"
            )),
            False,
        )

        self.assertIs(
            checkout_policy(load_workflow(
                "with:\n  persist-credentials: true\n"
            )),
            True,
        )

    def test_control_checkout_inventory(self):
        exceptions = []
        files = sorted(
            list(WORKFLOWS.glob("*.yml"))
            + list(WORKFLOWS.glob("*.yaml"))
        )

        self.assertTrue(files)

        for path in files:
            document = load_workflow(path.read_text())

            for job_name, job, step in checkout_steps(document):
                with self.subTest(
                    workflow=path.name,
                    job=job_name,
                    step=step.get("name"),
                ):
                    if checkout_policy(step):
                        exceptions.append(path.name)

                        self.assertIn(
                            path.name,
                            {"cachix.yml", "update-flake.yml"},
                        )

                        condition = job.get("if", "")

                        self.assertRegex(
                            condition,
                            r"github\.repository\s*==\s*"
                            r"'noctalia-dev/noctalia'",
                        )
                    else:
                        self.assertNotIn(
                            "token",
                            step["with"],
                        )

        self.assertEqual(
            sorted(exceptions),
            ["cachix.yml", "update-flake.yml"],
        )

    def test_updater_checkouts(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        expected_jobs = {
            "check",
            "upstream-support",
            "rebase-candidate",
            "validate",
            "promote",
        }

        actual_jobs = []

        for name, job, step in checkout_steps(workflow):
            with self.subTest(job=name):
                actual_jobs.append(name)

                self.assertEqual(
                    step["uses"],
                    "actions/checkout@d23441a48e516b6c34aea4fa41551a30e30af803",
                )

                self.assertIs(checkout_policy(step), False)

                self.assertEqual(
                    step["with"]["ref"],
                    "${{ github.sha }}",
                )

                self.assertNotIn("token", step["with"])

                condition = job.get("if", "")

                self.assertIn(
                    "github.repository == 'T4T3Z0R/noctalia'",
                    condition,
                )

                self.assertIn(
                    "github.ref == 'refs/heads/main'",
                    condition,
                )

        self.assertEqual(set(actual_jobs), expected_jobs)
        self.assertEqual(len(actual_jobs), len(expected_jobs))

    def test_candidate_job_separation(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        jobs = workflow["jobs"]

        self.assertEqual(set(jobs), {
            "check",
            "notify-tablet-support",
            "upstream-support",
            "rebase-candidate",
            "validate",
            "approval-ready",
            "promote",
            "notify",
        })

        self.assertEqual(jobs["rebase-candidate"]["needs"], "check")

        self.assertEqual(
            jobs["validate"]["needs"],
            ["check", "rebase-candidate"],
        )

        self.assertEqual(
            jobs["promote"]["needs"],
            [
                "check",
                "rebase-candidate",
                "validate",
                "approval-ready",
            ],
        )

        self.assertEqual(
            jobs["notify"]["needs"],
            [
                "check",
                "notify-tablet-support",
                "upstream-support",
                "rebase-candidate",
                "validate",
                "approval-ready",
                "promote",
            ],
        )

        for name in (
            "check",
            "upstream-support",
            "rebase-candidate",
            "validate",
            "promote",
        ):
            self.assertEqual(
                jobs[name]["permissions"],
                {"contents": "read"},
            )

        for name in (
            "notify-tablet-support",
            "approval-ready",
            "notify",
        ):
            self.assertEqual(jobs[name]["permissions"], {})

        for name in ("rebase-candidate", "validate"):
            job = jobs[name]

            self.assertNotIn("secrets.", str(job))
            self.assertNotIn("CUSTOM_GIT_TOKEN", str(job))
            self.assertNotIn("authenticated_git", str(job))
            self.assertNotIn("environment", job)

        self.assertNotIn("outputs", jobs["validate"])

        self.assertNotIn(
            "needs.validate.outputs",
            str(jobs["promote"]),
        )

        self.assertEqual(
            jobs["promote"]["environment"],
            "noctalia-source-promotion",
        )

        self.assertEqual(
            jobs["upstream-support"]["environment"],
            "noctalia-candidate",
        )

        for name in ("validate", "promote"):
            job = jobs[name]

            receivers = [
                step for step in job["steps"]
                if "receive-candidate.sh" in step.get("run", "")
            ]

            self.assertEqual(len(receivers), 1)

            receiver = receivers[0]

            self.assertNotIn("secrets.", str(receiver))

            self.assertEqual(
                receiver["env"]["CANDIDATE_SHA"],
                "${{ needs.rebase-candidate.outputs.candidate_sha }}",
            )

            self.assertEqual(
                receiver["env"]["BUNDLE_SHA256"],
                "${{ needs.rebase-candidate.outputs.bundle_sha256 }}",
            )

            self.assertEqual(
                receiver["env"]["LATEST_SHA"],
                "${{ needs.check.outputs.latest_sha }}",
            )

            self.assertEqual(
                receiver["env"]["LATEST_TAG"],
                "${{ needs.check.outputs.latest_tag }}",
            )

        promotion = jobs["promote"]

        self.assertNotIn("git checkout", str(promotion))
        self.assertNotIn("just build", str(promotion))
        self.assertNotIn("just test", str(promotion))
        self.assertNotIn("just lint", str(promotion))

        push = find_step(promotion, "Update custom branch")

        self.assertEqual(
            push["env"]["CANDIDATE_SHA"],
            "${{ needs.rebase-candidate.outputs.candidate_sha }}",
        )

        self.assertEqual(
            push["env"]["EXPECTED_CUSTOM_SHA"],
            "${{ needs.check.outputs.custom_sha }}",
        )

        self.assertIn(
            "--force-with-lease=refs/heads/custom:",
            push["run"],
        )


    def test_artifact_identity_binding(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        jobs = workflow["jobs"]
        rebase = jobs["rebase-candidate"]

        upload = find_step(
            rebase,
            "Upload exact candidate bundle",
        )

        self.assertEqual(upload["id"], "upload")

        self.assertEqual(
            upload["uses"],
            "actions/upload-artifact@ea165f8d65b6e75b540449e92b4886f43607fa02",
        )

        self.assertEqual(
            rebase["outputs"]["artifact_id"],
            "${{ steps.upload.outputs.artifact-id }}",
        )

        self.assertEqual(
            upload["with"]["path"],
            "${{ runner.temp }}/candidate-transfer/candidate.bundle",
        )

        self.assertEqual(
            upload["with"]["if-no-files-found"],
            "error",
        )

        expected_id = (
            "${{ needs.rebase-candidate.outputs.artifact_id }}"
        )

        for name, download_name in (
            ("validate", "Download exact candidate bundle"),
            ("promote", "Download original candidate bundle"),
        ):
            job = jobs[name]

            guard = find_step(
                job,
                "Require exact artifact identity",
            )

            download = find_step(job, download_name)

            self.assertEqual(
                download["uses"],
                "actions/download-artifact@d3f86a106a0bac45b974a628896c90dbdf5c8093",
            )

            self.assertEqual(
                guard["env"]["ARTIFACT_ID"],
                expected_id,
            )

            self.assertIn(
                '[[ "$ARTIFACT_ID" =~ ^[1-9][0-9]*$ ]]',
                guard["run"],
            )

            self.assertLess(
                job["steps"].index(guard),
                job["steps"].index(download),
            )

            self.assertEqual(
                download["with"],
                {
                    "artifact-ids": expected_id,
                    "path":
                        "${{ runner.temp }}/candidate-transfer",
                    "merge-multiple": True,
                },
            )

            receivers = [
                step for step in job["steps"]
                if "receive-candidate.sh" in step.get("run", "")
            ]

            self.assertEqual(len(receivers), 1)

            self.assertLess(
                job["steps"].index(download),
                job["steps"].index(receivers[0]),
            )

            downloads = [
                step for step in job["steps"]
                if step.get("uses", "").startswith(
                    "actions/download-artifact@"
                )
            ]

            self.assertEqual(downloads, [download])


    def test_authenticated_consumers(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        expected = {
            "upstream-support":
                "Record exact upstream marker",
            "promote":
                "Update custom branch",
        }

        actual = {}

        for name, job in workflow["jobs"].items():
            for step in job.get("steps", []):
                if "CUSTOM_GIT_TOKEN" not in step.get("env", {}):
                    continue

                with self.subTest(job=name):
                    self.assertNotIn(name, actual)

                    actual[name] = step["name"]
                    run = step["run"]

                    expected_credentials = {
                        "upstream-support": (
                            "marker",
                            "${{ steps.marker-token.outputs.token }}",
                        ),
                        "promote": (
                            "promotion",
                            "${{ secrets.CUSTOM_BRANCH_TOKEN }}",
                        ),
                    }

                    role, credential = expected_credentials[name]

                    self.assertEqual(
                        step["env"]["CUSTOM_GIT_ROLE"],
                        role,
                    )

                    self.assertEqual(
                        step["env"]["CUSTOM_GIT_TOKEN"],
                        credential,
                    )

                    self.assertIn("--force-with-lease=", run)
                    self.assertNotIn("--delete", run)

                    self.assertNotIn("${{", run)

                    revision_check = (
                        'test "$(git rev-parse HEAD)" = "$GITHUB_SHA"'
                    )

                    helper = (
                        'source "$GITHUB_WORKSPACE/'
                        '.github/scripts/authenticated-git.sh"'
                    )

                    self.assertLess(
                        run.index(revision_check),
                        run.index(helper),
                    )

                    self.assertIn("authenticated_git push", run)

                    self.assertNotRegex(
                        run,
                        r"(?m)^\s*git\s+push\b",
                    )

        self.assertEqual(actual, expected)

    def test_protected_credential_inventory(self):
        expected = {
            "CUSTOM_BRANCH_TOKEN": {
                ("update-custom.yml", "promote"),
            },
            "NOCTALIA_CANDIDATE_APP_PRIVATE_KEY": {
                ("update-custom.yml", "upstream-support"),
            },
            "PUSHOVER_APP_TOKEN": {
                ("update-custom.yml", "notify-tablet-support"),
                ("update-custom.yml", "approval-ready"),
                ("update-custom.yml", "notify"),
            },
            "PUSHOVER_USER_KEY": {
                ("update-custom.yml", "notify-tablet-support"),
                ("update-custom.yml", "approval-ready"),
                ("update-custom.yml", "notify"),
            },
        }

        actual = {name: set() for name in expected}
        environments = {}

        paths = sorted(
            list(WORKFLOWS.glob("*.yml"))
            + list(WORKFLOWS.glob("*.yaml"))
        )

        for path in paths:
            document = load_workflow(path.read_text())

            for job_name, job in document["jobs"].items():
                identity = (path.name, job_name)

                for credential in expected:
                    if f"secrets.{credential}" in str(job):
                        actual[credential].add(identity)

                if "environment" in job:
                    environments[identity] = job["environment"]

        self.assertEqual(actual, expected)

        self.assertEqual(
            environments,
            {
                ("update-custom.yml", "upstream-support"):
                    "noctalia-candidate",
                ("update-custom.yml", "promote"):
                    "noctalia-source-promotion",
                ("update-custom.yml", "notify-tablet-support"):
                    "noctalia-notifications",
                ("update-custom.yml", "approval-ready"):
                    "noctalia-notifications",
                ("update-custom.yml", "notify"):
                    "noctalia-notifications",
            },
        )

    def test_marker_installation_token(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        job = workflow["jobs"]["upstream-support"]

        token = find_step(
            job,
            "Create restricted marker installation token",
        )

        self.assertEqual(token["id"], "marker-token")

        self.assertEqual(
            token["uses"],
            "actions/create-github-app-token@"
            "29824e69f54612133e76f7eaac726eef6c875baf",
        )

        self.assertEqual(
            token["with"],
            {
                "app-id":
                    "${{ vars.NOCTALIA_CANDIDATE_APP_ID }}",
                "private-key":
                    "${{ secrets.NOCTALIA_CANDIDATE_APP_PRIVATE_KEY }}",
                "owner": "T4T3Z0R",
                "repositories": "noctalia",
                "permission-contents": "write",
                "skip-token-revoke": False,
            },
        )

        resolve = find_step(
            job,
            "Resolve detected upstream release",
        )

        publish = find_step(
            job,
            "Record exact upstream marker",
        )

        self.assertLess(
            job["steps"].index(resolve),
            job["steps"].index(token),
        )

        self.assertLess(
            job["steps"].index(token),
            job["steps"].index(publish),
        )

        self.assertIn(
            "upstream-marker.sh",
            resolve["run"],
        )

        self.assertIn(
            "upstream-marker.sh",
            publish["run"],
        )

        self.assertIn(
            "--force-with-lease=$ref:$EXPECTED_PREVIOUS",
            publish["run"],
        )

    def test_release_discovery_isolation(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        check = workflow["jobs"]["check"]
        compare = find_step(check, "Compare releases")
        run = compare["run"]

        self.assertIn("git init --bare --template=", run)

        self.assertIn(
            "refs/heads/custom:refs/remotes/origin/custom",
            run,
        )

        self.assertIn(
            "fetch --no-tags origin",
            run,
        )

        self.assertIn(
            "fetch --no-tags upstream",
            run,
        )

        self.assertNotIn("git fetch --force upstream", run)
        self.assertIn("git tag --points-at", run)

        self.assertIn("if latest < current:", run)

        self.assertIn(
            "Upstream release version regressed.",
            run,
        )
        self.assertIn("grep_status > 1", run)

    def test_marker_discovery_revision_binding(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        jobs = workflow["jobs"]
        check = jobs["check"]

        self.assertEqual(
            check["outputs"]["marker_revision"],
            "${{ steps.check.outputs.marker_revision }}",
        )

        compare = find_step(check, "Compare releases")

        self.assertIn(
            "marker_revision=absent",
            compare["run"],
        )

        self.assertIn(
            'marker_revision="$marker_sha"',
            compare["run"],
        )

        resolve = find_step(
            jobs["upstream-support"],
            "Resolve detected upstream release",
        )

        self.assertEqual(
            resolve["env"]["OBSERVED_MARKER"],
            "${{ needs.check.outputs.marker_revision }}",
        )

        self.assertIn(
            'previous="$OBSERVED_MARKER"',
            resolve["run"],
        )

        self.assertIn(
            '[[ "$marker_record" != "$expected_record" ]]',
            resolve["run"],
        )

        publish = find_step(
            jobs["upstream-support"],
            "Record exact upstream marker",
        )

        self.assertEqual(
            publish["env"]["EXPECTED_PREVIOUS"],
            "${{ steps.marker.outputs.previous }}",
        )

        self.assertIn(
            "--force-with-lease=$ref:$EXPECTED_PREVIOUS",
            publish["run"],
        )

    def test_production_rollback_retention(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        promotion = workflow["jobs"]["promote"]

        push = find_step(
            promotion,
            "Update custom branch",
        )

        run = push["run"]

        self.assertIn(
            'archive_ref="refs/heads/archive/custom-$EXPECTED_CUSTOM_SHA"',
            run,
        )

        self.assertIn(
            '[[ "$displaced" != "$EXPECTED_CUSTOM_SHA" ]]',
            run,
        )

        self.assertIn(
            'CUSTOM_GIT_ROLE=retention authenticated_git push origin',
            run,
        )

        self.assertIn(
            '"$EXPECTED_CUSTOM_SHA:$archive_ref"',
            run,
        )

        self.assertIn(
            '"--force-with-lease=$archive_ref:"',
            run,
        )

        self.assertIn(
            '[[ "$archive_record" != "$expected_archive" ]]',
            run,
        )

        production_push = run.index(
            '"$CANDIDATE_SHA:refs/heads/custom"'
        )

        retention_push = run.index(
            'CUSTOM_GIT_ROLE=retention authenticated_git push origin'
        )

        first_archive_verification = run.index(
            'test "$archive_record" = "$expected_archive"'
        )

        final_archive_verification = run.rindex(
            'test "$archive_record" = "$expected_archive"'
        )

        production_verification = run.index(
            'test "$production_record" = "$expected_production"'
        )

        self.assertLess(
            retention_push,
            first_archive_verification,
        )

        self.assertLess(
            first_archive_verification,
            production_push,
        )

        self.assertLess(
            production_push,
            production_verification,
        )

        self.assertLess(
            production_push,
            final_archive_verification,
        )

        self.assertEqual(
            promotion["environment"],
            "noctalia-source-promotion",
        )

        self.assertEqual(
            push["env"]["CUSTOM_GIT_ROLE"],
            "promotion",
        )

    def test_hardened_shell_interpolation(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        for name in (
            "upstream-support",
            "rebase-candidate",
            "validate",
            "promote",
        ):
            for step in workflow["jobs"][name]["steps"]:
                if "run" in step:
                    with self.subTest(
                        job=name,
                        step=step.get("name"),
                    ):
                        self.assertNotIn("${{", step["run"])

    def test_rebase_failure_notification(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        notify = workflow["jobs"]["notify"]

        self.assertIn("rebase-candidate", notify["needs"])

        self.assertIn(
            "needs.rebase-candidate.result == 'failure'",
            notify["if"],
        )



    def test_notification_sequencing(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        jobs = workflow["jobs"]

        expected = {
            "notify-tablet-support": "check",
            "upstream-support": [
                "check",
                "notify-tablet-support",
            ],
            "approval-ready": [
                "check",
                "rebase-candidate",
                "validate",
            ],
            "promote": [
                "check",
                "rebase-candidate",
                "validate",
                "approval-ready",
            ],
        }

        for name, dependencies in expected.items():
            with self.subTest(job=name):
                job = jobs[name]

                self.assertEqual(job["needs"], dependencies)

                self.assertNotIn(
                    "continue-on-error",
                    job,
                )

                self.assertNotRegex(
                    job["if"],
                    r"\b(always|failure|cancelled)\s*\(",
                )

                for step in job["steps"]:
                    self.assertNotIn(
                        "continue-on-error",
                        step,
                    )

        self.assertEqual(
            canonical_guard(
                jobs["notify-tablet-support"]["if"]
            ),
            canonical_guard(
                jobs["upstream-support"]["if"]
            ),
        )

        stop = find_step(
            jobs["upstream-support"],
            "Stop for manual review",
        )

        self.assertIn("::notice::", stop["run"])
        self.assertNotIn("exit 1", stop["run"])

        for name in (
            "notify-tablet-support",
            "upstream-support",
            "approval-ready",
            "rebase-candidate",
            "validate",
            "promote",
        ):
            self.assertIn(name, jobs["notify"]["needs"])

        for name in (
            "notify-tablet-support",
            "upstream-support",
            "approval-ready",
        ):
            self.assertIn(
                f"needs.{name}.result == 'failure'",
                jobs["notify"]["if"],
            )

    def test_notification_credential_isolation(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        jobs = workflow["jobs"]

        consumers = {
            "notify-tablet-support":
                "Deliver tablet-support notification",
            "approval-ready":
                "Deliver approval-ready notification",
            "notify":
                "Send Pushover notification",
        }

        for name, job in jobs.items():
            with self.subTest(job=name):
                if name not in consumers:
                    self.assertNotIn("PUSHOVER_APP_TOKEN", str(job))
                    self.assertNotIn("PUSHOVER_USER_KEY", str(job))
                    continue

                self.assertEqual(
                    job["environment"],
                    "noctalia-notifications",
                )

                self.assertEqual(job["permissions"], {})
                self.assertEqual(len(job["steps"]), 1)

                step = find_step(job, consumers[name])

                self.assertNotIn("uses", step)
                self.assertNotIn("${{", step["run"])

                self.assertEqual(
                    step["env"]["PUSHOVER_APP_TOKEN"],
                    "${{ secrets.PUSHOVER_APP_TOKEN }}",
                )

                self.assertEqual(
                    step["env"]["PUSHOVER_USER_KEY"],
                    "${{ secrets.PUSHOVER_USER_KEY }}",
                )

                for forbidden in (
                    "CUSTOM_BRANCH_TOKEN",
                    "CUSTOM_GIT_TOKEN",
                    "NOCTALIA_CANDIDATE_APP_PRIVATE_KEY",
                    "authenticated_git",
                ):
                    self.assertNotIn(forbidden, str(job))

                run = step["run"]

                self.assertIn("set -euo pipefail", run)
                self.assertIn("curl --fail", run)
                self.assertIn(
                    "https://api.pushover.net/1/messages.json",
                    run,
                )

                self.assertIn(
                    """jq -e '.status == 1'""",
                    run,
                )

                self.assertLess(
                    run.index("curl --fail"),
                    run.index("jq -e"),
                )

                self.assertNotIn("|| true", run)

    def test_approval_notification_identity(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        step = find_step(
            workflow["jobs"]["approval-ready"],
            "Deliver approval-ready notification",
        )

        expected = {
            "LATEST_TAG":
                "${{ needs.check.outputs.latest_tag }}",
            "LATEST_SHA":
                "${{ needs.check.outputs.latest_sha }}",
            "CUSTOM_SHA":
                "${{ needs.check.outputs.custom_sha }}",
            "CANDIDATE_SHA":
                "${{ needs.rebase-candidate.outputs.candidate_sha }}",
            "BUNDLE_SHA256":
                "${{ needs.rebase-candidate.outputs.bundle_sha256 }}",
            "ARTIFACT_ID":
                "${{ needs.rebase-candidate.outputs.artifact_id }}",
        }

        for name, expression in expected.items():
            self.assertEqual(step["env"][name], expression)

            self.assertIn(
                f"${name}",
                step["run"],
            )

        self.assertIn(
            "${CANDIDATE_SHA}",
            step["run"],
        )

        self.assertIn(
            "$GITHUB_STEP_SUMMARY",
            step["run"],
        )

        self.assertNotIn(
            "needs.validate.outputs",
            str(step),
        )



    def test_candidate_review_artifact(self):
        workflow = load_workflow(
            (WORKFLOWS / "update-custom.yml").read_text()
        )

        jobs = workflow["jobs"]
        rebase = jobs["rebase-candidate"]

        prepare = find_step(
            rebase,
            "Prepare exact candidate and export bundle",
        )

        upload = find_step(
            rebase,
            "Upload candidate review evidence",
        )

        self.assertEqual(upload["id"], "upload-review")

        self.assertEqual(
            upload["uses"],
            "actions/upload-artifact@"
            "ea165f8d65b6e75b540449e92b4886f43607fa02",
        )

        self.assertEqual(
            upload["with"]["path"],
            "${{ runner.temp }}/candidate-review/",
        )

        self.assertEqual(
            upload["with"]["if-no-files-found"],
            "error",
        )

        self.assertEqual(
            rebase["outputs"]["review_artifact_id"],
            "${{ steps.upload-review.outputs.artifact-id }}",
        )

        self.assertEqual(
            rebase["outputs"]["review_manifest_sha256"],
            "${{ steps.rebase.outputs.review_manifest_sha256 }}",
        )

        self.assertLess(
            rebase["steps"].index(prepare),
            rebase["steps"].index(upload),
        )

        run = prepare["run"]

        for required in (
            "--no-ext-diff",
            "--no-textconv",
            "--binary --full-index",
            '"$CUSTOM_SHA" "$candidate_sha" --',
            "identity.txt",
            "changes.txt",
            "candidate.patch",
            "sha256sum --strict -c SHA256SUMS",
            "67108864",
        ):
            self.assertIn(required, run)

        approval = find_step(
            jobs["approval-ready"],
            "Deliver approval-ready notification",
        )

        self.assertEqual(
            approval["env"]["REVIEW_ARTIFACT_ID"],
            "${{ needs.rebase-candidate.outputs.review_artifact_id }}",
        )

        self.assertEqual(
            approval["env"]["REVIEW_MANIFEST_SHA256"],
            "${{ needs.rebase-candidate.outputs.review_manifest_sha256 }}",
        )

        self.assertIn(
            'test "$REVIEW_ARTIFACT_ID" != "$ARTIFACT_ID"',
            approval["run"],
        )

        self.assertIn(
            "$REVIEW_MANIFEST_SHA256",
            approval["run"],
        )

        # Promotion remains bound exclusively to the
        # original independently reconstructed bundle.

        self.assertNotIn(
            "review_artifact_id",
            str(jobs["promote"]),
        )

        self.assertNotIn(
            "review_artifact_id",
            str(jobs["validate"]),
        )


POLICY_BRANCH = "control"


UPSTREAM = "github.repository == 'noctalia-dev/noctalia'"

FORK_MAIN = (
    "github.repository == 'T4T3Z0R/noctalia' && "
    "github.ref == 'refs/heads/main'"
)

READ_ONLY = {"contents": "read"}

WRITERS = {
    ("cachix.yml", "push"): {"contents": "write"},
    ("close-v4-issues.yml", "close-v4-issue"): {
        "contents": "read",
        "issues": "write",
    },
    ("label-issue-metadata.yml", "label-issue-metadata"): {
        "contents": "read",
        "issues": "write",
    },
    ("release.yml", "release"): {"contents": "write"},
    ("update-flake.yml", "update"): {"contents": "write"},
}

GUARDS = {
    ("cachix.yml", "cache"): UPSTREAM,
    ("cachix.yml", "push"): UPSTREAM,
    ("close-v4-issues.yml", "close-v4-issue"):
        UPSTREAM + " && (github.event.issue.state == 'open')",
    ("label-issue-metadata.yml", "label-issue-metadata"):
        UPSTREAM,
    ("mirror-codeberg.yml", "mirror"): UPSTREAM,
    ("release.yml", "release"): UPSTREAM,
    ("update-flake.yml", "update"): UPSTREAM,
}

EXPLICIT_PERMISSIONS = {}

if POLICY_BRANCH == "control":
    GUARDS.update({
        ("update-aur-package.yml", "aur-sync"): UPSTREAM,
        ("update-custom.yml", "check"):
            FORK_MAIN
            + " && !(github.event_name == 'workflow_dispatch'"
            + " && inputs.test_pushover == true)",
        ("update-custom.yml", "notify-tablet-support"):
            FORK_MAIN
            + " && needs.check.outputs.changed == 'true'"
            + " && needs.check.outputs.upstream_support == 'true'"
            + " && needs.check.outputs.support_already_reported != 'true'",
        ("update-custom.yml", "approval-ready"): FORK_MAIN,
        ("update-custom.yml", "upstream-support"):
            FORK_MAIN
            + " && needs.check.outputs.changed == 'true'"
            + " && needs.check.outputs.upstream_support == 'true'"
            + " && needs.check.outputs.support_already_reported != 'true'",
        ("update-custom.yml", "rebase-candidate"):
            FORK_MAIN
            + " && needs.check.outputs.changed == 'true'"
            + " && needs.check.outputs.upstream_support != 'true'",
        ("update-custom.yml", "validate"): FORK_MAIN,
        ("update-custom.yml", "promote"): FORK_MAIN,
        ("update-custom.yml", "notify"):
            "always() && " + FORK_MAIN + " && ("
            " (github.event_name == 'workflow_dispatch' && "
            "inputs.test_pushover == true) ||"
            " needs.check.result == 'failure' ||"
            " needs.notify-tablet-support.result == 'failure' ||"
            " needs.upstream-support.result == 'failure' ||"
            " needs.approval-ready.result == 'failure' ||"
            " needs.rebase-candidate.result == 'failure' ||"
            " needs.validate.result == 'failure' ||"
            " needs.promote.result == 'failure' )",
    })

    EXPLICIT_PERMISSIONS.update({
        ("update-custom.yml", name): READ_ONLY
        for name in (
            "check",
            "upstream-support",
            "rebase-candidate",
            "validate",
            "promote",
        )
    })

    EXPLICIT_PERMISSIONS.update({
        ("update-custom.yml", name): {}
        for name in (
            "notify-tablet-support",
            "approval-ready",
            "notify",
        )
    })

elif POLICY_BRANCH == "custom":
    WRITERS.update({
        ("enforce-pr-template.yml", "enforce"): {
            "contents": "write",
            "issues": "write",
            "pull-requests": "write",
        },
        ("stale-needs-info.yml", "stale"): {
            "issues": "write",
        },
        ("triage-waiting.yml", "waiting"): {
            "issues": "write",
        },
    })

    GUARDS.update({
        ("enforce-pr-template.yml", "enforce"): UPSTREAM,
        ("project-intake.yml", "intake"): UPSTREAM,
        ("stale-needs-info.yml", "stale"): UPSTREAM,
        ("triage-waiting.yml", "waiting"):
            UPSTREAM + " && !github.event.issue.pull_request",
    })

else:
    raise ValueError("Unknown permission policy branch")


def canonical_guard(condition):
    if not isinstance(condition, str):
        return ""

    condition = condition.strip()

    if condition.startswith("${{") and condition.endswith("}}"):
        condition = condition[3:-2].strip()

    # Preserve quoted literals exactly. Normalize only
    # whitespace outside literals and around parentheses.
    tokens = re.findall(
        r"'(?:[^']|'')*'|[^\s'()]+|[()]",
        condition,
    )

    return tuple(tokens)


def permission_violations(filename, document):
    violations = []

    defaults = document.get("permissions")

    if not isinstance(defaults, dict):
        return ["Missing explicit workflow permissions"]

    if any(value != "read" for value in defaults.values()):
        violations.append("Unexpected workflow-level authority")

    for name, job in document["jobs"].items():
        identity = (filename, name)

        effective = job.get("permissions", defaults)

        if not isinstance(effective, dict):
            violations.append(f"{name}: invalid permissions")
            continue

        if identity in WRITERS:
            if job.get("permissions") != WRITERS[identity]:
                violations.append(f"{name}: incorrect writer permissions")

        elif any(value != "read" for value in effective.values()):
            violations.append(f"{name}: unauthorized token permissions")

        if identity in EXPLICIT_PERMISSIONS:
            if job.get("permissions") != EXPLICIT_PERMISSIONS[identity]:
                violations.append(f"{name}: incorrect explicit permissions")

        if identity in GUARDS:
            if canonical_guard(job.get("if")) != canonical_guard(
                GUARDS[identity]
            ):
                violations.append(f"{name}: incorrect repository guard")

    return violations


class WorkflowPermissionTests(unittest.TestCase):
    def test_permission_inventory(self):
        writers = set()
        guards = set()
        explicit = set()

        paths = sorted(
            list(WORKFLOWS.glob("*.yml"))
            + list(WORKFLOWS.glob("*.yaml"))
        )

        self.assertTrue(paths)

        for path in paths:
            document = load_workflow(path.read_text())

            with self.subTest(workflow=path.name):
                self.assertEqual(
                    permission_violations(path.name, document),
                    [],
                )

                for name in document["jobs"]:
                    identity = (path.name, name)

                    if identity in WRITERS:
                        writers.add(identity)

                    if identity in GUARDS:
                        guards.add(identity)

                    if identity in EXPLICIT_PERMISSIONS:
                        explicit.add(identity)

        self.assertEqual(writers, set(WRITERS))
        self.assertEqual(guards, set(GUARDS))
        self.assertEqual(explicit, set(EXPLICIT_PERMISSIONS))

    def test_implicit_and_broad_permissions_rejected(self):
        for value in (
            None, "read-all", "write-all",
            {"contents": "write"},
        ):
            with self.subTest(value=value):
                self.assertTrue(permission_violations(
                    "example.yml",
                    {"permissions": value, "jobs": {}},
                ))

    def test_unapproved_writer_rejected(self):
        self.assertTrue(permission_violations(
            "example.yml",
            {
                "permissions": READ_ONLY,
                "jobs": {
                    "validate": {
                        "permissions": {"contents": "write"},
                    },
                },
            },
        ))

    def test_exact_writer_permissions_and_guard(self):
        document = {
            "permissions": {},
            "jobs": {
                "release": {
                    "permissions": {"contents": "write"},
                    "if": UPSTREAM,
                },
            },
        }

        self.assertEqual(
            permission_violations("release.yml", document),
            [],
        )

        for key, value in (
            ("permissions", None),
            ("permissions", {
                "contents": "write", "actions": "write",
            }),
            ("if", None),
            ("if", UPSTREAM + " || true"),
            ("if", "true"),
            ("if", FORK_MAIN),
        ):
            with self.subTest(key=key, value=value):
                modified = copy.deepcopy(document)
                modified["jobs"]["release"][key] = value

                self.assertTrue(permission_violations(
                    "release.yml", modified,
                ))

    def test_external_credential_guard(self):
        document = {
            "permissions": READ_ONLY,
            "jobs": {
                "mirror": {"if": UPSTREAM},
            },
        }

        self.assertEqual(
            permission_violations("mirror-codeberg.yml", document),
            [],
        )

        document["jobs"]["mirror"]["if"] = UPSTREAM + " || true"

        self.assertTrue(
            permission_violations("mirror-codeberg.yml", document)
        )

    def test_guard_normalization(self):
        self.assertEqual(
            canonical_guard(
                "${{ github.repository == 'noctalia-dev/noctalia' }}"
            ),
            canonical_guard(UPSTREAM),
        )

        self.assertNotEqual(
            canonical_guard(UPSTREAM + " || true"),
            canonical_guard(UPSTREAM),
        )

        self.assertNotEqual(
            canonical_guard(UPSTREAM.replace(
                "noctalia-dev/noctalia",
                "noctalia-dev/ noctalia",
            )),
            canonical_guard(UPSTREAM),
        )

    def test_duplicate_mapping_keys_rejected(self):
        with self.assertRaises(ValueError):
            load_workflow(
                "permissions:\n"
                "  contents: write\n"
                "  contents: read\n"
            )



# W01-D: Reviewed immutable direct workflow dependencies.
# Changes to these identities require dependency review.

D_APPROVED_ACTIONS = frozenset(
    ['actions/checkout@d23441a48e516b6c34aea4fa41551a30e30af803', 'actions/create-github-app-token@29824e69f54612133e76f7eaac726eef6c875baf', 'actions/download-artifact@d3f86a106a0bac45b974a628896c90dbdf5c8093', 'actions/github-script@f28e40c7f34bde8b3046d885e986cb6290c5673b', 'actions/upload-artifact@ea165f8d65b6e75b540449e92b4886f43607fa02', 'cachix/cachix-action@38b082610b782e7e93e209c35fd730d399dee866', 'cachix/install-nix-action@3dc140bfc76c49fbd4dd958429132e3746bcb086', 'softprops/action-gh-release@3bb12739c298aeb8a4eeaf626c5b8d85266b0e65', 'stefanzweifel/git-auto-commit-action@d0b01107b5db882071f96de5dd4b54961ea93f4c']
)

D_APPROVED_IMAGES = {'docker.io/library/archlinux@sha256:375a401bb3c6376b37f40b6dfa25067db37ec78d0b7af67ae6315f43a0184a9d': '\\bpacman\\s+-Syu\\b'}


def dependency_violations(document):
    import re

    violations = []

    for name, job in document["jobs"].items():
        if "uses" in job:
            violations.append(
                (name, "unreviewed reusable workflow")
            )

        for index, step in enumerate(
            job.get("steps", []), 1
        ):
            if "uses" not in step:
                continue

            action = step["uses"]

            if (
                not isinstance(action, str)
                or action not in D_APPROVED_ACTIONS
            ):
                violations.append(
                    (name, index, "unapproved action")
                )

        if "services" in job:
            violations.append(
                (name, "unreviewed service containers")
            )

        if "container" not in job:
            continue

        container = job["container"]

        image = (
            container.get("image")
            if isinstance(container, dict)
            else container
        )

        if (
            not isinstance(image, str)
            or image not in D_APPROVED_IMAGES
        ):
            violations.append(
                (name, "unapproved container image")
            )
            continue

        command = D_APPROVED_IMAGES[image]

        if not any(
            isinstance(step.get("run"), str)
            and re.search(command, step["run"])
            for step in job.get("steps", [])
        ):
            violations.append(
                (name, "expected package installation missing")
            )

    return violations


class WorkflowDependencyTests(unittest.TestCase):
    @staticmethod
    def fixture():
        return {
            "jobs": {
                "validate": {
                    "container": {
                        "image": 'docker.io/library/archlinux@sha256:375a401bb3c6376b37f40b6dfa25067db37ec78d0b7af67ae6315f43a0184a9d',
                    },
                    "steps": [
                        {
                            "run": (
                                "pacman -Syu --noconfirm "
                                "--needed git"
                            ),
                        },
                        {
                            "uses": 'actions/checkout@d23441a48e516b6c34aea4fa41551a30e30af803',
                        },
                    ],
                },
            },
        }

    def test_all_workflow_dependencies_approved(self):
        directory = (
            Path(__file__).resolve().parents[1]
            / "workflows"
        )

        paths = sorted(
            path for path in directory.iterdir()
            if path.suffix in {".yml", ".yaml"}
        )

        self.assertTrue(paths)

        action_count = 0
        container_count = 0

        for path in paths:
            with self.subTest(workflow=path.name):
                document = load_workflow(path.read_text())

                self.assertEqual(
                    dependency_violations(document),
                    [],
                )

                for job in document["jobs"].values():
                    action_count += sum(
                        "uses" in step
                        for step in job.get("steps", [])
                    )

                    container_count += int(
                        "container" in job
                    )

        self.assertGreater(action_count, 0)
        self.assertGreater(container_count, 0)

    def test_reviewed_dependencies_accepted(self):
        self.assertEqual(
            dependency_violations(self.fixture()),
            [],
        )

    def test_unapproved_actions_rejected(self):
        for action in (
            "actions/checkout@v6",
            "actions/checkout@main",
            "actions/checkout@" + "a" * 40,
            "other/checkout@"
            "d23441a48e516b6c34aea4fa41551a30e30af803",
            "actions/github-script@"
            "d746ffe35508b1917358783b479e04febd2b8f71",
            "./.github/actions/unknown",
            "docker://archlinux:latest",
            None,
            [],
        ):
            with self.subTest(action=action):
                document = self.fixture()

                document["jobs"]["validate"]["steps"][1][
                    "uses"
                ] = action

                self.assertTrue(
                    dependency_violations(document)
                )

    def test_unapproved_images_rejected(self):
        for image in (
            "archlinux:latest",
            "fedora:44",
            "docker.io/library/archlinux@sha256:" + "a" * 64,
            "example.invalid/library/archlinux@sha256:"
            "375a401bb3c6376b37f40b6dfa25067db37ec78d0b7af67ae6315f43a0184a9d",
            None,
            [],
        ):
            with self.subTest(image=image):
                document = self.fixture()

                document["jobs"]["validate"]["container"] = {
                    "image": image,
                }

                self.assertTrue(
                    dependency_violations(document)
                )

    def test_unreviewed_reusable_workflow_rejected(self):
        document = {
            "jobs": {
                "external": {
                    "uses": (
                        "other/repository/"
                        ".github/workflows/build.yml@main"
                    ),
                },
            },
        }

        self.assertTrue(
            dependency_violations(document)
        )

    def test_unreviewed_services_rejected(self):
        document = self.fixture()

        document["jobs"]["validate"]["services"] = {
            "database": {
                "image": "postgres:latest",
            },
        }

        self.assertTrue(
            dependency_violations(document)
        )

    def test_arch_rolling_upgrade_required(self):
        document = self.fixture()

        document["jobs"]["validate"]["steps"][0][
            "run"
        ] = "pacman -Sy --noconfirm git"

        self.assertTrue(
            dependency_violations(document)
        )



    def test_isolated_candidate_base_image(self):
        dockerfile = (
            Path(__file__).resolve().parents[1]
            / "scripts"
            / "candidate-validation.Dockerfile"
        )

        instructions = [
            line.strip()
            for line in dockerfile.read_text().splitlines()
            if line.strip().upper().startswith("FROM ")
        ]

        self.assertEqual(
            instructions,
            ["FROM " + 'docker.io/library/archlinux@sha256:375a401bb3c6376b37f40b6dfa25067db37ec78d0b7af67ae6315f43a0184a9d'],
        )


if __name__ == "__main__":
    unittest.main(verbosity=2)
