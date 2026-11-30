#!/usr/bin/env python3
"""Exercise trusted workflow enforcement with native Git objects."""

import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[2]

CHECKER = (
    ROOT / ".github/scripts/verify-candidate-workflows.py"
)

APPROVED = {
    "build-arch-package.yml":
        "53dde171eb4cb284cce9a21188879b11448003b87c852dcdf87fd8884c6f907f",
    "ci.yml":
        "fbff6cd730c4e641971fb7fff0608325350d98b2ce38e13df0d7e0d708194207",
    "lint-custom-workflows.yml":
        "6c32122fbe425ab8006fefe7c3d77a25c45047852e5d2a2dc55e5dc1cbfd3d19",
}


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def main():
    require(
        len(sys.argv) in (1, 2),
        "Expected zero or one workflow fixture directory.",
    )

    fixture = (
        Path(sys.argv[1])
        if len(sys.argv) == 2
        else ROOT / ".github/tests/fixtures/approved-custom-workflows"
    ).resolve(strict=True)

    contents = {}

    for name, digest in APPROVED.items():
        path = fixture / name

        require(
            path.is_file() and not path.is_symlink(),
            f"Invalid fixture: {name}",
        )

        content = path.read_bytes()

        require(
            hashlib.sha256(content).hexdigest() == digest,
            f"Fixture identity mismatch: {name}",
        )

        contents[name] = content

    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)

        home = root / "home"
        home.mkdir(mode=0o700)

        env = {
            "PATH": "/usr/bin:/bin",
            "HOME": str(home),
            "LANG": "C",
            "GIT_CONFIG_NOSYSTEM": "1",
            "GIT_CONFIG_GLOBAL": "/dev/null",
            "GIT_TERMINAL_PROMPT": "0",
            "GIT_NO_REPLACE_OBJECTS": "1",
        }

        def execute(args, cwd, environment=None):
            return subprocess.run(
                list(map(str, args)),
                cwd=cwd,
                env=env if environment is None else environment,
                capture_output=True,
                text=True,
                timeout=60,
            )

        def git(cwd, *args):
            result = execute(
                ["git", "-c", "core.hooksPath=/dev/null", *args],
                cwd,
            )

            require(
                result.returncode == 0,
                result.stderr,
            )

            return result.stdout.strip()

        source = root / "source"
        source.mkdir()

        git(
            source, "init",
            "--template=", "--initial-branch=main",
        )

        git(source, "config", "user.name", "Synthetic Test")
        git(
            source, "config", "user.email",
            "test@example.invalid",
        )

        workflows = source / ".github/workflows"
        workflows.mkdir(parents=True)

        for name, content in contents.items():
            path = workflows / name
            path.write_bytes(content)
            path.chmod(0o644)

        (source / "source.txt").write_text("baseline\n")

        git(source, "add", ".")
        git(source, "commit", "-m", "Approved workflow fixture")

        baseline = git(source, "rev-parse", "HEAD")

        bare = root / "receiver"
        bare.mkdir()

        git(bare, "init", "--bare", "--template=")

        def import_revision(revision):
            git(
                bare, "fetch", "--no-tags",
                str(source), revision,
            )

        def verify(name, revision, expected, cwd=bare,
                   environment=None):

            result = execute(
                [
                    sys.executable, "-I", "-B",
                    CHECKER, revision,
                ],
                cwd,
                environment,
            )

            require(
                (result.returncode == 0) == expected,
                f"{name}: unexpected result\n"
                f"{result.stdout}\n{result.stderr}",
            )

            require(
                not result.stdout.strip(),
                f"{name}: unexpected stdout",
            )

            marker = (
                "PASS: Trusted candidate workflow identities verified."
                if expected else
                "STOP: Trusted candidate workflow policy rejected."
            )

            require(
                marker in result.stderr,
                f"{name}: missing expected policy result",
            )

            print(f"PASS: {name}")

        def reset():
            git(source, "reset", "--hard", baseline)
            git(source, "clean", "-fd")

        def commit(name):
            git(source, "add", "-A")
            git(source, "commit", "-m", name)

            revision = git(source, "rev-parse", "HEAD")
            import_revision(revision)

            return revision

        def case(name, mutate, expected=False):
            reset()
            mutate()

            revision = commit(name)

            verify(name, revision, expected)

            return revision

        import_revision(baseline)

        verify(
            "Exact approved workflow inventory accepted",
            baseline, True,
        )

        case(
            "Application source changes accepted",
            lambda: (source / "source.txt").write_text(
                "legitimate application change\n"
            ),
            True,
        )

        def modify_candidate_policy():
            path = (
                source
                / ".github/tests/test_workflow_credentials.py"
            )

            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(
                "raise RuntimeError('must not execute')\n"
            )

        case(
            "Candidate-controlled policy not executed",
            modify_candidate_policy,
            True,
        )

        def add_workflow(name):
            (workflows / name).write_text(
                "name: Unapproved fixture\n"
            )

        retired = case(
            "Retired workflow rejected",
            lambda: add_workflow("mirror-codeberg.yml"),
        )

        case(
            "Unknown workflow rejected",
            lambda: add_workflow("unexpected.yml"),
        )

        case(
            "Additional YAML workflow rejected",
            lambda: add_workflow("unexpected.yaml"),
        )

        case(
            "Missing approved workflow rejected",
            lambda: (workflows / "ci.yml").unlink(),
        )

        def modify_workflow():
            path = workflows / "ci.yml"

            path.write_bytes(
                path.read_bytes() + b"\n# Modified fixture\n"
            )

        case(
            "Modified approved workflow rejected",
            modify_workflow,
        )

        case(
            "Executable workflow rejected",
            lambda: (workflows / "ci.yml").chmod(0o755),
        )

        def symlink_workflow():
            path = workflows / "ci.yml"
            path.unlink()
            path.symlink_to("../../source.txt")

        case(
            "Symbolic-link workflow rejected",
            symlink_workflow,
        )

        reset()

        git(
            source, "update-index",
            "--add", "--cacheinfo",
            f"160000,{baseline},.github/workflows/ci.yml",
        )

        git(source, "commit", "-m", "Synthetic gitlink")

        gitlink = git(source, "rev-parse", "HEAD")
        import_revision(gitlink)

        verify(
            "Submodule workflow rejected",
            gitlink, False,
        )

        def nested_helper():
            path = workflows / "scripts/helper.py"

            path.parent.mkdir()
            path.write_text("# Unexpected helper\n")

        case(
            "Nested workflow helper rejected",
            nested_helper,
        )

        def directory_as_file():
            shutil.rmtree(workflows)
            workflows.write_text("Unexpected file\n")

        case(
            "Workflow directory replaced by file rejected",
            directory_as_file,
        )

        def directory_as_symlink():
            shutil.rmtree(workflows)
            workflows.symlink_to("../source.txt")

        case(
            "Workflow directory replaced by symlink rejected",
            directory_as_symlink,
        )

        def attempted_policy_bypass():
            modify_candidate_policy()
            add_workflow("release.yml")

        case(
            "Candidate policy cannot authorize retired workflow",
            attempted_policy_bypass,
        )

        git(
            bare, "update-ref",
            f"refs/replace/{retired}", baseline,
        )

        replacement_env = dict(env)
        replacement_env.pop("GIT_NO_REPLACE_OBJECTS")

        verify(
            "Git replacement object cannot conceal retired workflow",
            retired, False,
            environment=replacement_env,
        )

        git(
            bare, "update-ref", "-d",
            f"refs/replace/{retired}",
        )

        verify(
            "Malformed commit identity rejected",
            "HEAD", False,
        )

        verify(
            "Nonexistent commit identity rejected",
            "0" * 40, False,
        )

        reset()

        verify(
            "Non-bare repository rejected",
            baseline, False,
            cwd=source,
        )

        verify(
            "Approved baseline remains valid after negative cases",
            baseline, True,
        )

        require(
            git(source, "rev-parse", "HEAD") == baseline,
            "Baseline revision changed.",
        )

        require(
            not git(source, "status", "--porcelain"),
            "Synthetic source worktree not clean.",
        )

    print("PASS: Native trusted workflow policy qualification.")
    print("No candidate code executed.")
    print("No real credentials or network operations used.")


if __name__ == "__main__":
    main()
