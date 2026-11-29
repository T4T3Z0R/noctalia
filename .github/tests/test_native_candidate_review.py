#!/usr/bin/env python3
"""Qualify actual candidate review generation using native Git."""

from pathlib import Path
import hashlib
import os
import subprocess
import tempfile
import unittest

import yaml


ROOT = Path(__file__).resolve().parents[2]

WORKFLOW = ROOT / ".github/workflows/update-custom.yml"

CONTROL = "d" * 40
BUNDLE = "e" * 64


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


class NativeCandidateReviewTests(unittest.TestCase):

    @classmethod
    def setUpClass(cls):
        document = yaml.load(
            WORKFLOW.read_text(),
            Loader=yaml.BaseLoader,
        )

        steps = document["jobs"]["rebase-candidate"]["steps"]

        matches = [
            step for step in steps
            if step.get("name") ==
            "Prepare exact candidate and export bundle"
        ]

        assert len(matches) == 1

        source = matches[0]["run"]

        start_marker = (
            "# Generate review evidence from exact Git objects."
        )

        end_marker = (
            '  printf \'candidate_sha=%s\\n\' "$candidate_sha"'
        )

        assert source.count(start_marker) == 1
        assert source.count(end_marker) == 1

        start = source.index(start_marker)
        end = source.index(end_marker, start)

        block = source[start:end].rstrip()

        # Exclude the following candidate-output brace group.
        assert block.endswith("{")

        cls.review_source = (
            "set -euo pipefail\n"
            + block[:-1].rstrip()
            + "\n"
        )

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(
            prefix="native-candidate-review-"
        )

        self.addCleanup(temporary.cleanup)

        self.root = Path(temporary.name)

        self.repository = self.root / "repository"
        self.repository.mkdir()

        self.home = self.root / "home"
        self.home.mkdir()

        self.runner = self.root / "runner"
        self.runner.mkdir()

        self.output = self.root / "github-output"

        self.review = self.runner / "candidate-review"

        self.environment = {
            "PATH": os.environ["PATH"],
            "HOME": str(self.home),
            "LANG": "C",
            "LC_ALL": "C",
            "GIT_CONFIG_NOSYSTEM": "1",
            "GIT_CONFIG_GLOBAL": "/dev/null",
            "GIT_TERMINAL_PROMPT": "0",
            "GIT_ALLOW_PROTOCOL": "file",
            "GIT_AUTHOR_NAME": "Qualification",
            "GIT_AUTHOR_EMAIL": "test@example.invalid",
            "GIT_COMMITTER_NAME": "Qualification",
            "GIT_COMMITTER_EMAIL": "test@example.invalid",
        }

        self.git(
            "init",
            "--template=",
            "--initial-branch=fixture",
            "--object-format=sha1",
        )

        self.git("config", "core.hooksPath", "/dev/null")
        self.git("config", "core.fileMode", "true")

        self.write("source.txt", b"original source\n")
        self.write("removed.txt", b"remove this\n")
        self.write("binary.dat", bytes(range(256)))
        self.write("script.sh", b"#!/bin/sh\nexit 0\n")

        self.write(
            ".github/workflows/build.yml",
            b"name: Original build\n",
        )

        self.write("justfile", b"build:\n    echo original\n")

        self.write(
            ".gitattributes",
            b"binary.dat -diff\n",
        )

        (self.repository / "link").symlink_to("source.txt")

        self.git("add", "--all")
        self.git("commit", "-m", "Production fixture")

        self.production = self.git("rev-parse", "HEAD")

        self.write("source.txt", b"updated source\n")
        self.write("added.txt", b"new file\n")
        self.write("binary.dat", bytes(reversed(range(256))))

        (self.repository / "removed.txt").unlink()

        (self.repository / "script.sh").chmod(0o755)

        (self.repository / "link").unlink()
        (self.repository / "link").symlink_to("added.txt")

        self.write(
            ".github/workflows/build.yml",
            b"name: Updated build\n",
        )

        self.write("justfile", b"build:\n    echo updated\n")

        self.git("add", "--all")
        self.git("commit", "-m", "Candidate fixture")

        self.candidate = self.git("rev-parse", "HEAD")
        self.candidate_tree = self.git(
            "rev-parse", "HEAD^{tree}"
        )

    def write(self, name, contents):
        destination = self.repository / name
        destination.parent.mkdir(parents=True, exist_ok=True)
        destination.write_bytes(contents)

    def git(self, *arguments, environment=None):
        result = subprocess.run(
            ["git", *arguments],
            cwd=self.repository,
            env=environment or self.environment,
            capture_output=True,
            text=True,
            timeout=30,
            check=True,
        )

        return result.stdout.strip()

    def generate(self, overrides=None):
        environment = self.environment | {
            "RUNNER_TEMP": str(self.runner),
            "GITHUB_OUTPUT": str(self.output),
            "GITHUB_SHA": CONTROL,
            "CUSTOM_SHA": self.production,
            "candidate_sha": self.candidate,
            "LATEST_SHA": self.production,
            "LATEST_TAG": "v9.8.7",
            "bundle_sha256": BUNDLE,
        }

        environment.update(overrides or {})

        return subprocess.run(
            [
                "bash",
                "--noprofile",
                "--norc",
                "-e",
                "-o",
                "pipefail",
                "-c",
                self.review_source,
            ],
            cwd=self.repository,
            env=environment,
            capture_output=True,
            text=True,
            timeout=60,
        )

    def require_success(self, result):
        self.assertEqual(
            result.returncode,
            0,
            result.stdout + result.stderr,
        )

    def verify_manifest(self):
        self.assertEqual(
            {path.name for path in self.review.iterdir()},
            {
                "identity.txt",
                "changes.txt",
                "candidate.patch",
                "SHA256SUMS",
            },
        )

        manifest = self.review / "SHA256SUMS"

        entries = {}

        for line in manifest.read_text().splitlines():
            digest, name = line.split("  ", 1)

            self.assertNotIn(name, entries)

            entries[name] = digest

        self.assertEqual(
            set(entries),
            {
                "identity.txt",
                "changes.txt",
                "candidate.patch",
            },
        )

        for name, digest in entries.items():
            self.assertEqual(
                sha256(self.review / name),
                digest,
            )

        self.assertEqual(
            self.output.read_text().strip(),
            f"review_manifest_sha256={sha256(manifest)}",
        )

    def test_exact_candidate_tree_reconstruction(self):
        result = self.generate()

        self.require_success(result)
        self.verify_manifest()

        # Use a separate Git index rather than modifying
        # the fixture's actual checked-out source tree.

        environment = self.environment | {
            "GIT_INDEX_FILE": str(
                self.root / "reconstruction.index"
            ),
        }

        self.git(
            "read-tree",
            self.production,
            environment=environment,
        )

        self.git(
            "apply",
            "--cached",
            "--binary",
            str(self.review / "candidate.patch"),
            environment=environment,
        )

        reconstructed = self.git(
            "write-tree",
            environment=environment,
        )

        self.assertEqual(
            reconstructed,
            self.candidate_tree,
        )

        self.assertEqual(
            self.git("rev-parse", "HEAD"),
            self.candidate,
        )

        self.assertEqual(
            self.git("status", "--porcelain"),
            "",
        )

    def test_identical_tree_review(self):
        result = self.generate({
            "candidate_sha": self.production,
        })

        self.require_success(result)
        self.verify_manifest()

        self.assertEqual(
            (self.review / "candidate.patch").read_bytes(),
            b"",
        )

        self.assertIn(
            "PASS: Review patch reconstructs exact candidate tree.",
            result.stdout,
        )

        self.assertEqual(
            list(self.runner.glob("review-index.*")),
            [],
        )

    def test_runtime_reconstruction_failure(self):
        # Inject a mismatch into the extracted operational
        # source to prove manifest publication fails closed.
        self.assertEqual(
            self.review_source.count(
                'test "$reconstructed_tree" = "$expected_tree"'
            ),
            1,
        )

        self.review_source = self.review_source.replace(
            'test "$reconstructed_tree" = "$expected_tree"',
            'test "$reconstructed_tree" = '
            '0000000000000000000000000000000000000000',
            1,
        )

        result = self.generate()

        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.output.exists())
        self.assertFalse(
            (self.review / "SHA256SUMS").exists()
        )

        self.assertEqual(
            list(self.runner.glob("review-index.*")),
            [],
        )

    def test_unusual_paths_and_gitlinks_in_bare_repository(self):
        unusual = "review path" + chr(9) + "tab" + chr(10) + "line"

        self.git("mv", "source.txt", unusual)

        self.git(
            "update-index",
            "--add",
            "--cacheinfo",
            f"160000,{self.production},fixture-submodule",
        )

        self.git("commit", "-m", "Unusual paths and Gitlink")

        self.production = self.git("rev-parse", "HEAD")

        self.write(unusual, b"modified unusual path\n")
        self.write("another path.txt", b"new path\n")

        self.git("add", "--", unusual, "another path.txt")

        self.git(
            "update-index",
            "--cacheinfo",
            f"160000,{self.candidate},fixture-submodule",
        )

        self.git("commit", "-m", "Change unusual path and Gitlink")

        self.candidate = self.git("rev-parse", "HEAD")

        bare = self.root / "review.git"

        self.git("clone", "--bare", str(self.repository), str(bare))

        self.repository = bare

        self.assertEqual(
            self.git("rev-parse", "--is-bare-repository"),
            "true",
        )

        result = self.generate()

        self.require_success(result)
        self.verify_manifest()

        self.assertIn(
            "PASS: Review patch reconstructs exact candidate tree.",
            result.stdout,
        )

        patch = (self.review / "candidate.patch").read_text()

        self.assertIn("fixture-submodule", patch)
        self.assertIn("Subproject commit", patch)
        self.assertIn("another path.txt", patch)

        self.assertEqual(
            list(self.runner.glob("review-index.*")),
            [],
        )

    def test_review_size_rejection(self):
        # Exercise the actual rejection path with a small
        # synthetic limit rather than allocate a 64 MiB patch.
        self.assertEqual(
            self.review_source.count("-le 67108864"),
            1,
        )

        self.review_source = self.review_source.replace(
            "-le 67108864",
            "-le 1",
            1,
        )

        result = self.generate()

        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(self.output.exists())
        self.assertFalse(
            (self.review / "SHA256SUMS").exists()
        )

    def test_identity_and_security_relevant_changes(self):
        result = self.generate()

        self.require_success(result)
        self.verify_manifest()

        identity = dict(
            line.split("=", 1)
            for line in (
                self.review / "identity.txt"
            ).read_text().splitlines()
        )

        self.assertEqual(
            identity,
            {
                "production": self.production,
                "candidate": self.candidate,
                "upstream": self.production,
                "upstream_tag": "v9.8.7",
                "control": CONTROL,
                "bundle_sha256": BUNDLE,
            },
        )

        changes = (
            self.review / "changes.txt"
        ).read_text()

        patch = (
            self.review / "candidate.patch"
        ).read_text()

        for path in (
            "source.txt",
            "binary.dat",
            "added.txt",
            "removed.txt",
            "script.sh",
            "link",
            ".github/workflows/build.yml",
            "justfile",
        ):
            self.assertIn(path, changes)
            self.assertIn(path, patch)

        self.assertIn("GIT binary patch", patch)
        self.assertIn("old mode 100644", patch)
        self.assertIn("new mode 100755", patch)

        self.assertIn("deleted file mode", patch)
        self.assertIn("new file mode", patch)

    def test_external_diff_is_not_executed(self):
        marker = self.root / "external-diff-executed"

        executable = self.root / "external-diff"

        executable.write_text(
            "#!/bin/sh\n"
            f"touch '{marker}'\n"
            "exit 99\n"
        )

        executable.chmod(0o700)

        result = self.generate({
            "GIT_EXTERNAL_DIFF": str(executable),
        })

        self.require_success(result)

        self.assertFalse(marker.exists())

        self.verify_manifest()

    def test_invalid_commit_fails_without_identity_output(self):
        result = self.generate({
            "candidate_sha": "0" * 40,
        })

        self.assertNotEqual(result.returncode, 0)

        self.assertFalse(self.output.exists())

    def test_existing_review_directory_rejected(self):
        self.review.mkdir()

        sentinel = self.review / "sentinel"

        sentinel.write_text("preserve existing data\n")

        result = self.generate()

        self.assertNotEqual(result.returncode, 0)

        self.assertEqual(
            sentinel.read_text(),
            "preserve existing data\n",
        )

        self.assertFalse(self.output.exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
