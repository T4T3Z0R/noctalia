#!/usr/bin/env python3
"""Regression coverage for custom workflow checkout credentials."""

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


    def test_custom_checkout_inventory(self):
        count = 0
        for path in sorted(WORKFLOWS.iterdir()):
            if path.suffix.lower() not in {".yml", ".yaml"}:
                continue
            document = load_workflow(path.read_text())
            for job_name, job, step in checkout_steps(document):
                with self.subTest(workflow=path.name, job=job_name):
                    self.assertIs(checkout_policy(step), False)
                    self.assertNotIn("token", step["with"])
                    count += 1
        self.assertGreater(count, 0)


POLICY_BRANCH = "custom"


UPSTREAM = "github.repository == 'noctalia-dev/noctalia'"

FORK_MAIN = (
    "github.repository == 'T4T3Z0R/noctalia' && "
    "github.ref == 'refs/heads/main'"
)

READ_ONLY = {"contents": "read"}

WRITERS = {}

GUARDS = {}

EXPLICIT_PERMISSIONS = {}

# No inherited write authority or upstream-only guards remain.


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

    def test_retired_writer_rejected_even_with_upstream_guard(self):
        document = {
            "permissions": READ_ONLY,
            "jobs": {"release": {
                "permissions": {"contents": "write"},
                "if": UPSTREAM,
            }},
        }
        self.assertTrue(permission_violations("release.yml", document))

    def test_no_approved_writer_or_guard_exceptions(self):
        self.assertEqual(WRITERS, {})
        self.assertEqual(GUARDS, {})
        self.assertEqual(EXPLICIT_PERMISSIONS, {})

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

D_APPROVED_ACTIONS = frozenset({
    'actions/cache/restore@0057852bfaa89a56745cba8c7296529d2fc39830',
    'actions/cache/save@0057852bfaa89a56745cba8c7296529d2fc39830',
    'actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1',
})

D_APPROVED_IMAGES = {'docker.io/archlinux/archlinux@sha256:b7a32ec7d45aec1ff470ab93f5f8d886de774e718a452957fbb99a457cc9178c': '\\bpacman\\s+-Syu\\b', 'docker.io/library/fedora@sha256:15da97ed9aa94dd3d92c3925eb89520f6c80e07ea7ee24cba848d1f8b6912b3e': '\\bdnf\\s+install\\b'}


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
                        "image": 'docker.io/archlinux/archlinux@sha256:b7a32ec7d45aec1ff470ab93f5f8d886de774e718a452957fbb99a457cc9178c',
                    },
                    "steps": [
                        {
                            "run": (
                                "pacman -Syu --noconfirm "
                                "--needed git"
                            ),
                        },
                        {
                            "uses": 'actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1',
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
            "actions/checkout@v7",
            "actions/checkout@v7.0.1",
            "actions/checkout@d23441a48e516b6c34aea4fa41551a30e30af803",
            "actions/checkout@main",
            "actions/checkout@" + "a" * 40,
            "other/checkout@"
            "3d3c42e5aac5ba805825da76410c181273ba90b1",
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
            "docker.io/library/archlinux@sha256:375a401bb3c6376b37f40b6dfa25067db37ec78d0b7af67ae6315f43a0184a9d",
            "fedora:44",
            "docker.io/archlinux/archlinux@sha256:" + "a" * 64,
            "example.invalid/archlinux/archlinux@sha256:"
            "b7a32ec7d45aec1ff470ab93f5f8d886de774e718a452957fbb99a457cc9178c",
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



    def test_fedora_dependency_installation_required(self):
        document = self.fixture()
        job = document["jobs"]["validate"]

        job["container"]["image"] = 'docker.io/library/fedora@sha256:15da97ed9aa94dd3d92c3925eb89520f6c80e07ea7ee24cba848d1f8b6912b3e'
        job["steps"][0]["run"] = "dnf install -y git"

        self.assertEqual(
            dependency_violations(document),
            [],
        )

        job["steps"][0]["run"] = "dnf --version"

        self.assertTrue(
            dependency_violations(document)
        )




APPROVED_WORKFLOWS = frozenset({
    'build-arch-package.yml',
    'ci.yml',
    'lint-custom-workflows.yml',
})


def workflow_inventory_violations(names):
    actual = set(names)
    return (actual - APPROVED_WORKFLOWS, APPROVED_WORKFLOWS - actual)


class WorkflowInventoryTests(unittest.TestCase):
    def test_exact_workflow_inventory(self):
        paths = [path for path in WORKFLOWS.iterdir()
                 if path.suffix.lower() in {".yml", ".yaml"}]
        for path in paths:
            self.assertTrue(path.is_file() and not path.is_symlink(), path)
        self.assertEqual(workflow_inventory_violations(p.name for p in paths),
                         (set(), set()))

    def test_inventory_rejects_retired_and_unknown_workflows(self):
        for name in ("mirror-codeberg.yml", "cachix.yml", "release.yml",
                     "unreviewed.yaml", "new-publisher.yml"):
            with self.subTest(name=name):
                self.assertEqual(
                    workflow_inventory_violations(APPROVED_WORKFLOWS | {name}),
                    ({name}, set()),
                )
        for name in APPROVED_WORKFLOWS:
            self.assertEqual(
                workflow_inventory_violations(APPROVED_WORKFLOWS - {name}),
                (set(), {name}),
            )




# W01-D6: Explicit cache authority policy.
CACHE_WRITE_EXCEPTION = ('ci.yml', 'build')


def cache_authority_violations(name, document):
    violations = []

    if document.get("cache-mode") != "none":
        violations.append("workflow cache authority must be none")

    for job_name, job in document.get("jobs", {}).items():
        approved = (name, job_name) == CACHE_WRITE_EXCEPTION

        if approved:
            if job.get("cache-mode") != "write":
                violations.append("approved cache mode missing")
        elif "cache-mode" in job:
            violations.append("unauthorized job cache override")

        cache_steps = [
            step for step in job.get("steps", [])
            if str(step.get("uses", "")).lower().startswith(
                "actions/cache"
            )
        ]

        if not approved:
            if cache_steps:
                violations.append("unauthorized cache consumer")
            continue

        expected = [
            {
                "name": "Restore ccache",
                "uses": (
                    "actions/cache/restore@"
                    "0057852bfaa89a56745cba8c7296529d2fc39830"
                ),
                "with": {
                    "path": ".ccache",
                    "key": "ccache-arch-${{ github.sha }}",
                    "restore-keys": "ccache-arch-",
                },
            },
            {
                "name": "Save ccache",
                "if": "github.event_name == 'push'",
                "uses": (
                    "actions/cache/save@"
                    "0057852bfaa89a56745cba8c7296529d2fc39830"
                ),
                "with": {
                    "path": ".ccache",
                    "key": "ccache-arch-${{ github.sha }}",
                },
            },
        ]

        if cache_steps != expected:
            violations.append("approved cache consumer mismatch")

        if job.get("environment") is not None:
            violations.append("cache consumer uses protected environment")

        permissions = job.get(
            "permissions", document.get("permissions")
        )

        if permissions != {"contents": "read"}:
            violations.append("cache consumer permissions mismatch")

    return violations


class CacheAuthorityTests(unittest.TestCase):

    def test_all_workflow_cache_authority(self):
        root = Path(__file__).resolve().parents[2]
        directory = root / ".github/workflows"

        paths = sorted(
            path for path in directory.iterdir()
            if path.suffix in {".yml", ".yaml"}
        )

        self.assertTrue(paths)

        for path in paths:
            with self.subTest(workflow=path.name):
                document = load_workflow(path.read_text())

                self.assertEqual(
                    cache_authority_violations(
                        path.name, document
                    ),
                    [],
                )

    def test_default_cache_denial_accepted(self):
        document = {
            "cache-mode": "none",
            "jobs": {"test": {"steps": []}},
        }

        self.assertEqual(
            cache_authority_violations("fixture.yml", document),
            [],
        )

    def test_missing_or_invalid_cache_mode_rejected(self):
        for mode in (None, "read", "write", True, [], {}):
            with self.subTest(mode=mode):
                document = {
                    "jobs": {"test": {"steps": []}},
                }

                if mode is not None:
                    document["cache-mode"] = mode

                self.assertTrue(
                    cache_authority_violations(
                        "fixture.yml", document
                    )
                )

    def test_unauthorized_job_overrides_rejected(self):
        for mode in ("none", "read", "write", True, None):
            with self.subTest(mode=mode):
                document = {
                    "cache-mode": "none",
                    "jobs": {
                        "publish": {
                            "cache-mode": mode,
                            "steps": [],
                        },
                    },
                }

                self.assertTrue(
                    cache_authority_violations(
                        "fixture.yml", document
                    )
                )

    def test_unauthorized_cache_consumers_rejected(self):
        for action in (
            "actions/cache@v4",
            "actions/cache/restore@v4",
            "actions/cache/save@v4",
            "Actions/Cache@v4",
        ):
            with self.subTest(action=action):
                document = {
                    "cache-mode": "none",
                    "jobs": {
                        "build-fedora": {
                            "steps": [{"uses": action}],
                        },
                    },
                }

                self.assertTrue(
                    cache_authority_violations(
                        "ci.yml", document
                    )
                )

    def test_approved_cache_exception_cannot_expand(self):
        import copy

        if CACHE_WRITE_EXCEPTION is None:
            return

        root = Path(__file__).resolve().parents[2]

        name, job = CACHE_WRITE_EXCEPTION

        document = load_workflow(
            (root / ".github/workflows" / name).read_text()
        )

        self.assertEqual(
            cache_authority_violations(name, document),
            [],
        )

        for mutation in (
            "missing-mode",
            "protected-environment",
            "write-permission",
            "unconditional-save",
            "foreign-cache-key",
        ):
            with self.subTest(mutation=mutation):
                changed = copy.deepcopy(document)
                target = changed["jobs"][job]

                if mutation == "missing-mode":
                    del target["cache-mode"]

                elif mutation == "protected-environment":
                    target["environment"] = "protected"

                elif mutation == "write-permission":
                    target["permissions"] = {"contents": "write"}

                else:
                    save = next(
                        step for step in target["steps"]
                        if step.get("name") == "Save ccache"
                    )

                    if mutation == "unconditional-save":
                        del save["if"]
                    else:
                        save["with"]["key"] = "foreign-cache"

                self.assertTrue(
                    cache_authority_violations(name, changed)
                )


if __name__ == "__main__":
    unittest.main(verbosity=2)
