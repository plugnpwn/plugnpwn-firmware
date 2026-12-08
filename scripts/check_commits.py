# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Check the commit messages of this repository.

Two rules are checked:

- The subject of every commit, merge commits included, follows Conventional
  Commits, ``<type>[(<scope>)][!]: <description>``. It has at most 72
  characters, no final period and no trailing white space. Git takes the
  text up to the first blank line as the subject, so the subject is one line
  and the line after it is blank. Every character of the subject is
  printable (``str.isprintable()``), which rules out control and format
  characters, code points that are unassigned or for private use, and white
  space other than the space.
- Every merge commit carries a ``Signed-off-by:`` trailer of its committer.

Usage, from anywhere inside the repository::

    python3 scripts/check_commits.py --base <rev> --head <rev>
    python3 scripts/check_commits.py --message-file <path>

The first form checks every commit that is reachable from ``<head>`` and not
from ``<base>``. A base made only of zeros, which GitHub sends for a new
branch, checks every commit that is reachable from ``<head>``. The second form
checks the subject of a commit message file, as git will record it after its
default clean-up; a ``commit-msg`` hook calls it as::

    exec python3 scripts/check_commits.py --message-file "$1"

The second form lets a subject pass that git commit writes for a commit to be
folded later, one that starts with ``fixup!``, ``squash!`` or ``amend!`` and a
space, so that the hook does not stop ``git commit --fixup`` or ``--squash``.
The first form refuses such a subject: the commit must be folded, with
``git rebase -i --autosquash``, before it is pushed. The hook does not check
the message that an ``amend!`` commit carries for the commit it amends, and
git does not run the hook when it folds that commit: the first form checks
it after the fold.

Each finding is printed on a line of its own, followed by a line with the
count. The exit status is 0 without findings, 1 with at least one finding and
2 on a usage or git error.
"""

import argparse
import dataclasses
import enum
import io
import itertools
import re
import subprocess
import sys
from collections.abc import Sequence
from pathlib import Path

PROG = "check_commits.py"

TYPES = frozenset(
    {"feat", "fix", "docs", "style", "refactor", "perf", "test", "build", "ci", "chore", "revert"}
)
MAX_SUBJECT_LENGTH = 72
SIGN_OFF_KEY = "Signed-off-by"


class Rule(enum.StrEnum):
    """A rule of the check, by the word that names it in a finding."""

    TYPE = "type"
    FORMAT = "format"
    LENGTH = "length"
    PERIOD = "period"
    WHITESPACE = "whitespace"
    MERGE_SIGN_OFF = "merge sign-off"


# <type>[(<scope>)][!]: <description>. The type and the scope are matched
# loosely here and checked on their own, so that a subject with a wrong type
# is reported as a wrong type and not as a wrong format.
_HEADER = re.compile(r"(?P<type>[^\s()!:]+)(?:\((?P<scope>[^()]*)\))?!?: \S.*")
_SCOPE = re.compile(r"[a-z0-9][a-z0-9_./-]*")
_HASH = re.compile(r"[0-9a-f]{40}|[0-9a-f]{64}")

# The white space of git. A line made only of these characters is blank to
# git, and git's clean-up of a message strips them from the end of every line.
# Unlike str.isspace(), git counts no form feed, no vertical tab and no
# character outside ASCII as white space.
_GIT_WHITE_SPACE = " \t\r"

# The scissors line that git commit writes into the message file with
# --verbose, above the diff, and with --cleanup=scissors. Git drops it and
# every line below it from the message.
_SCISSORS_LINE = "# ------------------------ >8 ------------------------"

# The prefixes of the subjects that git commit writes for a commit that git
# rebase --autosquash is to fold into an earlier one: "fixup! " with --fixup,
# "squash! " with --squash and "amend! " with --fixup=amend: or reword:. The
# rest of such a subject is the subject of the earlier commit.
_FOLD_PREFIXES = ("fixup! ", "squash! ", "amend! ")

# The fields that git log prints for each commit, separated by NUL characters;
# with -z every commit ends with a NUL character as well. Git prints the
# message, and the trailers it finds in it, only up to the first NUL character
# of the message, so no field contains the separator and no message can shift
# the fields. (Git commit refuses a NUL character in a message, but a commit
# object written without git's checks can still hold one.)
_LOG_FIELDS = (
    "%H",  # the full hash
    "%h",  # the abbreviated hash, for the findings
    "%P",  # the hashes of the parents
    "%cn",  # the committer name, as recorded
    "%ce",  # the committer email, as recorded
    # The keys and the values of the sign-off trailers, as git's own trailer
    # parser finds them, one per line.
    f"%(trailers:key={SIGN_OFF_KEY},keyonly,unfold,separator=%x0A)",
    f"%(trailers:key={SIGN_OFF_KEY},valueonly,unfold,separator=%x0A)",
    "%B",  # the raw message
)
_LOG_FORMAT = "%x00".join(_LOG_FIELDS)


class CheckError(Exception):
    """A usage or git error that keeps the check from looking at the commits."""


@dataclasses.dataclass(frozen=True)
class Commit:
    """What the check needs to know about one commit."""

    abbreviated_hash: str
    parent_count: int
    committer: str  # "Name <email>", as recorded in the commit
    sign_offs: tuple[str, ...]  # the values of its Signed-off-by trailers
    message: str


@dataclasses.dataclass(frozen=True)
class Finding:
    """A rule that a subject breaks; commit is None for a message file."""

    commit: str | None
    rule: Rule
    subject: str

    def __str__(self) -> str:
        """Return the line that reports the finding."""
        text = f"{self.rule}: {printable(self.subject)}"
        return text if self.commit is None else f"{self.commit} {text}"


def check_subject(subject: str) -> list[Rule]:
    """Return the rules that a subject breaks, in the order of Rule.

    The header of Conventional Commits is one line. A subject of more than one
    line, its lines joined by line feeds, breaks the format rule; its type is
    the type of its first line, and its length counts each line feed as one
    character, as git shows a space there.

    A subject with a character that is not printable, as str.isprintable()
    decides, breaks the format rule as well: a control character such as an
    escape, a carriage return or a tab, a format character such as a
    right-to-left override or a zero width space, a code point that is
    unassigned or for private use, or white space other than the space, such
    as a no-break space. Such characters can make a subject show differently
    from what it holds. Which code points are assigned depends on the Unicode
    version that the running Python knows. White space at the end of the
    subject, as str.isspace() decides, breaks only the white space rule.
    """
    first_line, line_feed, _ = subject.partition("\n")
    rules: list[Rule] = []
    header = _HEADER.fullmatch(first_line)
    if header is not None and header["type"] not in TYPES:
        rules.append(Rule.TYPE)
    scope = None if header is None else header["scope"]
    if (
        header is None
        or (scope is not None and _SCOPE.fullmatch(scope) is None)
        or line_feed
        or not subject.rstrip().isprintable()
    ):
        rules.append(Rule.FORMAT)
    if len(subject) > MAX_SUBJECT_LENGTH:
        rules.append(Rule.LENGTH)
    if subject.rstrip().endswith("."):
        rules.append(Rule.PERIOD)
    if subject != subject.rstrip():
        rules.append(Rule.WHITESPACE)
    return rules


def _is_blank(line: str) -> bool:
    """Return whether a line is blank to git: empty or made only of git's white space."""
    return line.strip(_GIT_WHITE_SPACE) == ""


def commit_subject(message: str) -> str:
    """Return the subject of a commit message, as recorded.

    Git takes the text up to the first blank line as the subject and shows its
    lines joined by spaces, in ``git log --oneline``, ``git format-patch`` and
    ``%s``. The subject is returned with its lines as recorded, joined by line
    feeds, so that a subject of more than one line breaks the format rule. A
    message that starts with a blank line has that line as its subject.
    """
    first_line, *other_lines = message.split("\n")
    if _is_blank(first_line):
        return first_line
    continuation = itertools.takewhile(lambda line: not _is_blank(line), other_lines)
    return "\n".join([first_line, *continuation])


def message_file_subject(text: str) -> str:
    """Return the subject of a commit message file, as git will record it.

    A commit-msg hook reads the file before git cleans it up. After the editor
    git then drops the comment lines (``#``), strips its white space from the
    end of every line and drops the blank lines at the start; with --verbose
    or --cleanup=scissors it first drops the scissors line and every line
    below it. The subject is therefore the first line above a scissors line
    that is neither a comment nor blank, joined by line feeds with the lines
    that follow it up to the first blank line, comment lines left out; or an
    empty string when there is no such line.

    The hook cannot see the clean-up mode of the commit, so the check of the
    recorded commits, with --base and --head, remains the one that counts. It
    also judges what this function cannot: a commit whose clean-up keeps the
    comment lines, so that one of them can become the subject (``git commit
    -m`` or ``-F`` without the editor, and ``--cleanup=whitespace``,
    ``scissors`` or ``verbatim``), and a scissors line typed into a message
    without --verbose or --cleanup=scissors, where git keeps the lines below
    it.
    """
    lines: list[str] = []
    for line in text.split("\n"):
        if line == _SCISSORS_LINE:
            break
        if line.startswith("#"):
            continue
        kept = line.rstrip(_GIT_WHITE_SPACE)
        if kept:
            lines.append(kept)
        elif lines:
            break
    return "\n".join(lines)


def check_commit(commit: Commit) -> list[Finding]:
    """Return the findings of one commit."""
    subject = commit_subject(commit.message)
    rules = check_subject(subject)
    if commit.parent_count > 1 and commit.committer not in commit.sign_offs:
        rules.append(Rule.MERGE_SIGN_OFF)
    return [Finding(commit.abbreviated_hash, rule, subject) for rule in rules]


def printable(text: str) -> str:
    """Return text with its unprintable characters escaped.

    A finding then stays on one line, and a control character in a commit
    message cannot change what a terminal or a CI log shows.
    """
    return "".join(
        character if character.isprintable() else character.encode("unicode_escape").decode()
        for character in text
    )


def run_git(*arguments: str) -> subprocess.CompletedProcess[bytes]:
    """Run git in the current directory, without a shell, and return the result.

    Replacement objects are ignored, so that the commits are seen as recorded.
    """
    try:
        return subprocess.run(
            ["git", "--no-replace-objects", *arguments],
            stdin=subprocess.DEVNULL,
            capture_output=True,
            check=False,
        )
    except OSError as error:
        raise CheckError(f"cannot run git: {error}") from error


def _git_message(result: subprocess.CompletedProcess[bytes]) -> str:
    """Return the error output of git as one line, or an empty string."""
    return " ".join(result.stderr.decode("utf-8", "replace").split())


def is_null_revision(revision: str) -> bool:
    """Return whether a revision consists only of zeros, as for a new branch."""
    return revision != "" and revision.strip("0") == ""


def resolve(option: str, revision: str) -> str:
    """Return the full hash of the commit that a revision names."""
    if revision == "" or revision.startswith("-"):
        raise CheckError(f"{option} {revision!r} is not a revision")
    result = run_git("rev-parse", "--verify", "--quiet", f"{revision}^{{commit}}")
    full_hash = result.stdout.decode("ascii", "replace").strip()
    if result.returncode != 0 or _HASH.fullmatch(full_hash) is None:
        detail = _git_message(result)
        raise CheckError(
            f"cannot resolve {option} {revision!r} to a commit" + (f": {detail}" if detail else "")
        )
    return full_hash


def _parse_commit(fields: Sequence[bytes]) -> Commit:
    """Return the commit that the fields of git log describe."""
    full_hash, abbreviated_hash, parents = (
        field.decode("ascii", "replace") for field in fields[:3]
    )
    parent_hashes = parents.split()
    if (
        _HASH.fullmatch(full_hash) is None
        or abbreviated_hash == ""
        or not full_hash.startswith(abbreviated_hash)
        or any(_HASH.fullmatch(parent) is None for parent in parent_hashes)
    ):
        raise CheckError("unexpected output from git log")
    try:
        name, email, keys, values, message = (field.decode("utf-8") for field in fields[3:])
    except UnicodeDecodeError as error:
        raise CheckError(f"commit {abbreviated_hash} is not valid UTF-8") from error
    # Keys are never empty, so an empty field means no trailer; a value can be empty.
    trailer_keys = keys.split("\n") if keys else []
    trailer_values = values.split("\n") if trailer_keys else []
    if len(trailer_keys) != len(trailer_values):
        raise CheckError("unexpected output from git log")
    return Commit(
        abbreviated_hash=abbreviated_hash,
        parent_count=len(parent_hashes),
        committer=f"{name} <{email}>",
        sign_offs=tuple(
            value
            for key, value in zip(trailer_keys, trailer_values, strict=True)
            if key == SIGN_OFF_KEY
        ),
        message=message,
    )


def list_commits(base: str | None, head: str) -> list[Commit]:
    """Return the commits reachable from head and not from base, parents first.

    Both are full commit hashes; without a base, every commit that is reachable
    from head is returned.
    """
    shallow = run_git("rev-parse", "--is-shallow-repository")
    if shallow.returncode != 0:
        raise CheckError(f"git rev-parse failed: {_git_message(shallow)}")
    if shallow.stdout.strip() != b"false":
        raise CheckError("the repository is shallow, so commits may be missing: fetch its history")
    revisions = [head] if base is None else [head, f"^{base}"]
    result = run_git(
        "log",
        "-z",
        f"--format={_LOG_FORMAT}",
        "--topo-order",
        "--reverse",
        # Keep the output independent of the configuration of the user.
        "--encoding=UTF-8",
        "--no-show-signature",
        "--no-use-mailmap",
        "--no-notes",
        *revisions,
        "--",
    )
    if result.returncode != 0:
        raise CheckError(f"git log failed: {_git_message(result)}")
    *items, last = result.stdout.split(b"\0")
    if last != b"" or len(items) % len(_LOG_FIELDS) != 0:
        raise CheckError("unexpected output from git log")
    return [
        _parse_commit(items[start : start + len(_LOG_FIELDS)])
        for start in range(0, len(items), len(_LOG_FIELDS))
    ]


def read_message_file(path: str) -> str:
    """Return the text of a commit message file."""
    try:
        data = Path(path).read_bytes()
    except OSError as error:
        raise CheckError(f"cannot read {path!r}: {error.strerror or error}") from error
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError as error:
        raise CheckError(f"{path!r} is not valid UTF-8") from error


def _count(number: int, noun: str) -> str:
    """Return a number with a noun, in the plural unless the number is 1."""
    return f"{number} {noun}" if number == 1 else f"{number} {noun}s"


def _parse_arguments(argv: Sequence[str] | None) -> argparse.Namespace:
    """Return the parsed command line; exit with status 2 on a usage error."""
    parser = argparse.ArgumentParser(
        prog=PROG,
        description="Check commit subjects against Conventional Commits "
        "and the sign-off of merge commits.",
        allow_abbrev=False,
    )
    parser.add_argument(
        "--base",
        metavar="REV",
        help="skip the commits reachable from REV; a REV of only zeros skips none",
    )
    parser.add_argument("--head", metavar="REV", help="check the commits reachable from REV")
    parser.add_argument(
        "--message-file",
        metavar="PATH",
        help="check the subject of the commit message in PATH, as a commit-msg hook",
    )
    arguments = parser.parse_args(argv)
    if arguments.message_file is not None:
        if arguments.base is not None or arguments.head is not None:
            parser.error("--message-file cannot be combined with --base or --head")
    elif arguments.base is None or arguments.head is None:
        parser.error("give both --base and --head, or --message-file")
    return arguments


def main(argv: Sequence[str] | None = None) -> int:
    """Run the check and return the exit status."""
    arguments = _parse_arguments(argv)
    try:
        if arguments.message_file is not None:
            subject = message_file_subject(read_message_file(arguments.message_file))
            # A commit for a later fold passes the hook; the check of the range refuses it.
            rules = [] if subject.startswith(_FOLD_PREFIXES) else check_subject(subject)
            findings = [Finding(None, rule, subject) for rule in rules]
            checked = _count(1, "message")
        else:
            base = None if is_null_revision(arguments.base) else resolve("--base", arguments.base)
            head = resolve("--head", arguments.head)
            commits = list_commits(base, head)
            findings = [finding for commit in commits for finding in check_commit(commit)]
            checked = _count(len(commits), "commit")
    except CheckError as error:
        print(f"{PROG}: error: {error}", file=sys.stderr)
        return 2
    for finding in findings:
        print(finding)
    if findings:
        print(f"{_count(len(findings), 'finding')}, {checked} checked")
        return 1
    print(f"{checked} checked")
    return 0


if __name__ == "__main__":
    if isinstance(sys.stdout, io.TextIOWrapper):
        sys.stdout.reconfigure(errors="backslashreplace")
    sys.exit(main())
