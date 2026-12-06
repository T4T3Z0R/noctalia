#!/usr/bin/env python3
"""Verify candidate workflow Git objects against trusted identities."""

import hashlib
import re
import subprocess
import sys


APPROVED = {
    b".github/workflows/build-arch-package.yml":
        "396d859f19ef7692801851a08af60796b76f500f89157c3845d1476f5abeb410",
    b".github/workflows/ci.yml":
        "b3b75d27492cfcb9262c75c80001f5c6911f7529936d1bb107f98f6638e02015",
    b".github/workflows/lint-custom-workflows.yml":
        "a210f9f4f5f87c70d6acdacbbfcedaa386d4673c6ef364c381ddca64d7721c43",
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
