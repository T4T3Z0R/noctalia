#!/usr/bin/env python3
"""Verify candidate workflow Git objects against trusted identities."""

import hashlib
import re
import subprocess
import sys


APPROVED = {
    b".github/workflows/build-arch-package.yml":
        "08e44c7fe0b339b332c7605c9c4076804dd22c01c42564cb47bf9d6f4fe0ba38",
    b".github/workflows/ci.yml":
        "ccf4f1a6eb9f0777f0099a9b1c6a2f22902b587a49fbcf3ee6033ac567edac96",
    b".github/workflows/lint-custom-workflows.yml":
        "2fbcebaa5c549aef1aa68ae46abe19dcb283ce5805160e5982693b1da9becd86",
}


def git(*args):
    return subprocess.check_output(
        [
            "git",
            "--no-replace-objects",
            "-c", "core.hooksPath=/dev/null",
            "-c", "core.fsmonitor=false",
            "-c", "credential.helper=",
            *args,
        ],
        stderr=subprocess.PIPE,
        timeout=60,
    )


def require(condition, message):
    if not condition:
        raise ValueError(message)


def verify(candidate):
    require(
        re.fullmatch(r"[0-9a-f]{40}", candidate),
        "Invalid candidate identity.",
    )

    require(
        git("rev-parse", "--is-bare-repository").strip()
        == b"true",
        "Expected a bare receiver repository.",
    )

    require(
        git(
            "rev-parse",
            "--verify",
            f"{candidate}^{{commit}}",
        ).strip() == candidate.encode("ascii"),
        "Candidate commit identity mismatch.",
    )

    entries = git(
        "ls-tree",
        "-r",
        "-t",
        "-z",
        "--full-tree",
        candidate,
        "--",
        ".github/workflows",
    )

    actual = {}
    directories = set()

    for entry in entries.split(b"\0"):
        if not entry:
            continue

        metadata, path = entry.split(b"\t", 1)
        mode, kind, identity = metadata.split(b" ")

        if kind == b"tree":
            require(
                mode == b"040000",
                "Invalid workflow directory mode.",
            )
            require(
                path in {b".github", b".github/workflows"},
                "Unexpected workflow subdirectory.",
            )
            require(
                path not in directories,
                "Duplicate workflow directory.",
            )
            directories.add(path)
            continue

        require(
            path not in actual,
            "Duplicate workflow path.",
        )

        require(
            mode == b"100644" and kind == b"blob",
            "Workflow must be a regular non-executable blob.",
        )

        require(
            re.fullmatch(rb"[0-9a-f]{40}", identity),
            "Invalid workflow object identity.",
        )

        actual[path] = identity.decode("ascii")

    require(
        directories == {b".github", b".github/workflows"},
        "Workflow directory missing.",
    )

    require(
        set(actual) == set(APPROVED),
        "Candidate workflow inventory mismatch.",
    )

    for path, expected in sorted(APPROVED.items()):
        identity = actual[path]

        size = int(
            git("cat-file", "-s", identity).strip()
        )

        require(
            0 < size <= 1048576,
            "Workflow blob exceeds permitted size.",
        )

        content = git("cat-file", "blob", identity)

        require(
            len(content) == size,
            "Workflow blob size mismatch.",
        )

        require(
            hashlib.sha256(content).hexdigest() == expected,
            "Approved workflow content identity mismatch.",
        )


def main():
    require(
        len(sys.argv) == 2,
        "Expected exact candidate commit identity.",
    )

    verify(sys.argv[1])

    print(
        "PASS: Trusted candidate workflow identities verified.",
        file=sys.stderr,
    )


if __name__ == "__main__":
    try:
        main()
    except (
        ValueError,
        OSError,
        subprocess.SubprocessError,
    ):
        print(
            "STOP: Trusted candidate workflow policy rejected.",
            file=sys.stderr,
        )
        sys.exit(1)
