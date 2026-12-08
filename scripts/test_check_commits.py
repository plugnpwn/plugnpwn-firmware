# Copyright (c) 2026 Anastasios Kaltakis
# SPDX-License-Identifier: Apache-2.0

"""Tests of check_commits.py.

Run them from the top of the repository::

    python3 -m unittest discover -s scripts -p 'test_*.py'

The tests that need commits create a repository in a temporary directory and
remove it afterwards. Every git command of these tests, including those that
check_commits.py runs, sees none of the git configuration of the machine and
uses an identity of its own, so that no signing key, hook or template of the
user takes part. The hook tests install check_commits.py as the commit-msg
hook of such a repository and run git commit with an editor of their own.
"""

import os
import shlex
import subprocess
import sys
import tempfile
import unittest
from collections.abc import Sequence
from pathlib import Path

import check_commits
from check_commits import Rule

SCRIPT = Path(__file__).resolve().with_name("check_commits.py")

# The types that a subject may have, as the rule lists them.
TYPES = (
    "feat",
    "fix",
    "docs",
    "style",
    "refactor",
    "perf",
    "test",
    "build",
    "ci",
    "chore",
    "revert",
)

# Subjects with a character that is not printable, which breaks the format rule, each
# with the subject as a finding prints it.
UNPRINTABLE_SUBJECTS = (
    ("feat: add the\x1b[2Jkeyboard", "feat: add the\\x1b[2Jkeyboard"),
    ("feat: add the\rkeyboard", "feat: add the\\rkeyboard"),
    ("feat: add the\tkeyboard", "feat: add the\\tkeyboard"),
    ("feat: add the \N{RIGHT-TO-LEFT OVERRIDE}keyboard", "feat: add the \\u202ekeyboard"),
    ("feat: \N{ZERO WIDTH SPACE}add the keyboard", "feat: \\u200badd the keyboard"),
    ("feat: add the\N{ZERO WIDTH SPACE}keyboard", "feat: add the\\u200bkeyboard"),
    ("feat: add the\N{NO-BREAK SPACE}keyboard", "feat: add the\\xa0keyboard"),
    # A code point for private use.
    ("feat: add the \ue000 keyboard", "feat: add the \\ue000 keyboard"),
)

AUTHOR_NAME = "Test Author"
AUTHOR_EMAIL = "author@example.com"
COMMITTER_NAME = "Test Committer"
COMMITTER_EMAIL = "committer@example.com"
AUTHOR = f"{AUTHOR_NAME} <{AUTHOR_EMAIL}>"
COMMITTER = f"{COMMITTER_NAME} <{COMMITTER_EMAIL}>"
SOMEBODY_ELSE = "Somebody Else <somebody@example.com>"
DATE = "2026-01-01T12:00:00+00:00"
RAW_DATE = "1767268800 +0000"  # DATE as a commit object records it
NULL_HASH = "0" * 40

# The scissors line that git commit --verbose writes above the diff.
SCISSORS_LINE = "# ------------------------ >8 ------------------------"

# An editor for git commit. It types the content of the file named by its first
# argument at the top of the message file, above what git wrote there, as a
# user types on the empty first line, and keeps a copy of what git wrote.
EDITOR = """\
import sys
from pathlib import Path

typed, message = Path(sys.argv[1]), Path(sys.argv[2])
written = message.read_bytes()
typed.with_suffix(".seen").write_bytes(written)
message.write_bytes(typed.read_bytes() + written)
"""

# The options of git commit that make a commit for a later fold of HEAD, each with the
# prefix that git writes in front of the subject of HEAD.
FOLD_OPTIONS = (
    ("--fixup=HEAD", "fixup!"),
    ("--squash=HEAD", "squash!"),
    ("--fixup=amend:HEAD", "amend!"),
    ("--fixup=reword:HEAD", "amend!"),
)


def isolated_environment(root: Path) -> dict[str, str]:
    """Return an environment in which git ignores the configuration of the machine.

    The variables of git are dropped, the global and the system configuration
    are switched off, templates come from an empty directory, git looks for no
    repository above root, and commits get an identity of their own.
    """
    templates = root / "templates"
    templates.mkdir()
    environment = {name: value for name, value in os.environ.items() if not name.startswith("GIT_")}
    environment.pop("XDG_CONFIG_HOME", None)
    environment.update(
        HOME=str(root),
        GIT_CONFIG_GLOBAL="/dev/null",
        GIT_CONFIG_NOSYSTEM="1",
        GIT_TEMPLATE_DIR=str(templates),
        GIT_CEILING_DIRECTORIES=str(root),
        GIT_AUTHOR_NAME=AUTHOR_NAME,
        GIT_AUTHOR_EMAIL=AUTHOR_EMAIL,
        GIT_AUTHOR_DATE=DATE,
        GIT_COMMITTER_NAME=COMMITTER_NAME,
        GIT_COMMITTER_EMAIL=COMMITTER_EMAIL,
        GIT_COMMITTER_DATE=DATE,
        PYTHONIOENCODING="utf-8",
    )
    return environment


class Repository:
    """A git repository whose commits all have the empty tree."""

    def __init__(self, path: Path, environment: dict[str, str]) -> None:
        self.path = path
        self.environment = environment
        self._git(path.parent, "init", "--quiet", "--initial-branch=main", str(path))
        if Path(self.git("rev-parse", "--show-toplevel")) != path:
            raise AssertionError(f"git does not use the repository in {path}")
        self.empty_tree = self.git("mktree")

    def _git(self, directory: Path, *arguments: str, stdin: str = "") -> str:
        result = subprocess.run(
            ["git", *arguments],
            cwd=directory,
            env=self.environment,
            input=stdin.encode("utf-8"),
            capture_output=True,
            check=False,
        )
        if result.returncode != 0:
            error = result.stderr.decode("utf-8", "replace")
            raise AssertionError(f"git {' '.join(arguments)} failed: {error}")
        return result.stdout.decode("utf-8").rstrip("\n")

    def git(self, *arguments: str, stdin: str = "") -> str:
        """Run git in the repository and return its output without the final newline."""
        return self._git(self.path, *arguments, stdin=stdin)

    def commit(self, message: str, *parents: str) -> str:
        """Record a commit with exactly this message and these parents; return its hash."""
        options = [option for parent in parents for option in ("-p", parent)]
        return self.git("commit-tree", *options, self.empty_tree, stdin=message)

    def commit_literally(self, message: str, *parents: str) -> str:
        """Write a commit object without the checks of git; return its hash.

        Git commit refuses some messages that a commit object can still hold,
        such as one with a NUL character.
        """
        header = [
            f"tree {self.empty_tree}",
            *(f"parent {parent}" for parent in parents),
            f"author {AUTHOR} {RAW_DATE}",
            f"committer {COMMITTER} {RAW_DATE}",
        ]
        content = "".join(f"{line}\n" for line in header) + "\n" + message
        return self.git(
            "hash-object", "--literally", "-t", "commit", "-w", "--stdin", stdin=content
        )

    def short(self, commit: str) -> str:
        """Return the abbreviated hash of a commit."""
        return self.git("rev-parse", "--short", commit)


class ScratchTestCase(unittest.TestCase):
    """A test with a temporary directory and an isolated environment of its own."""

    def setUp(self) -> None:
        directory = tempfile.TemporaryDirectory(prefix="check-commits-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.environment = isolated_environment(self.root)
        self.outside = self.root / "outside"
        self.outside.mkdir()

    def run_check(self, directory: Path, *arguments: str) -> subprocess.CompletedProcess[str]:
        """Run check_commits.py in a directory and return its status and output."""
        return self.run_command(directory, sys.executable, str(SCRIPT), *arguments)

    def run_command(self, directory: Path, *command: str) -> subprocess.CompletedProcess[str]:
        """Run a command in a directory and return its status and output."""
        result = subprocess.run(
            command,
            cwd=directory,
            env=self.environment,
            stdin=subprocess.DEVNULL,
            capture_output=True,
            check=False,
        )
        return subprocess.CompletedProcess(
            result.args,
            result.returncode,
            result.stdout.decode("utf-8"),
            result.stderr.decode("utf-8"),
        )

    def assertOutput(
        self, result: subprocess.CompletedProcess[str], status: int, *lines: str
    ) -> None:
        """Assert the exit status and the exact output, with nothing on standard error."""
        expected = "".join(f"{line}\n" for line in lines)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (status, expected, ""))

    def assertUsageOrGitError(
        self, result: subprocess.CompletedProcess[str], *fragments: str
    ) -> None:
        """Assert exit status 2, no output and an error message with every fragment."""
        self.assertEqual((result.returncode, result.stdout), (2, ""), result.stderr)
        for fragment in fragments:
            self.assertIn(fragment, result.stderr)


class RepositoryTestCase(ScratchTestCase):
    """A test with a repository of its own."""

    def setUp(self) -> None:
        super().setUp()
        self.repo = Repository(self.root / "repo", self.environment)

    def assertCheck(self, arguments: Sequence[str], status: int, *lines: str) -> None:
        """Run check_commits.py in the repository and assert its status and output."""
        self.assertOutput(self.run_check(self.repo.path, *arguments), status, *lines)

    def assertError(self, arguments: Sequence[str], *fragments: str) -> None:
        """Run check_commits.py in the repository and assert a usage or git error."""
        self.assertUsageOrGitError(self.run_check(self.repo.path, *arguments), *fragments)


class SubjectRuleTest(unittest.TestCase):
    """The subject rule, on subjects alone."""

    def assertRules(self, subject: str, *rules: Rule) -> None:
        """Assert that a subject breaks exactly these rules."""
        self.assertEqual(check_commits.check_subject(subject), list(rules), repr(subject))

    def test_every_type(self) -> None:
        self.assertEqual(check_commits.TYPES, frozenset(TYPES))
        for commit_type in TYPES:
            with self.subTest(commit_type):
                self.assertRules(f"{commit_type}: change the keyboard function")

    def test_scope(self) -> None:
        for subject in (
            "feat(usb): add the HID keyboard function",
            "fix(drivers/blink): stop the timer first",
            "docs(readme.md): describe the build",
            "build(west_manifest-2): pin the modules",
            "ci(2fa): check the commits",
        ):
            with self.subTest(subject):
                self.assertRules(subject)

    def test_breaking_change(self) -> None:
        self.assertRules("feat!: drop the old report format")
        self.assertRules("feat(usb)!: drop the old report format")
        self.assertRules("feat!(usb): drop the old report format", Rule.FORMAT)

    def test_length(self) -> None:
        self.assertRules("feat: " + "a" * 66)
        self.assertRules("feat: " + "a" * 67, Rule.LENGTH)
        # Code points count, not bytes: this letter takes two bytes in UTF-8.
        letter = "\N{LATIN SMALL LETTER E WITH ACUTE}"
        self.assertRules("feat: " + letter * 66)
        self.assertRules("feat: " + letter * 67, Rule.LENGTH)

    def test_unknown_type(self) -> None:
        for subject in (
            "feature: add the keyboard",
            "wip: add the keyboard",
            "fixup: add the keyboard",
        ):
            with self.subTest(subject):
                self.assertRules(subject, Rule.TYPE)

    def test_upper_case_type(self) -> None:
        for subject in (
            "Feat: add the keyboard",
            "FIX: repair the keyboard",
            "Docs(usb): describe the keyboard",
        ):
            with self.subTest(subject):
                self.assertRules(subject, Rule.TYPE)

    def test_no_space_after_the_colon(self) -> None:
        self.assertRules("feat:add the keyboard", Rule.FORMAT)
        self.assertRules("feat(usb):add the keyboard", Rule.FORMAT)
        self.assertRules("feat:\tadd the keyboard", Rule.FORMAT)

    def test_two_spaces(self) -> None:
        self.assertRules("feat:  add the keyboard", Rule.FORMAT)

    def test_empty_description(self) -> None:
        self.assertRules("feat:", Rule.FORMAT)
        self.assertRules("feat(usb)!:", Rule.FORMAT)
        self.assertRules("feat: ", Rule.FORMAT, Rule.WHITESPACE)

    def test_final_period(self) -> None:
        self.assertRules("feat: add the keyboard.", Rule.PERIOD)
        self.assertRules("feat: add the keyboard...", Rule.PERIOD)

    def test_trailing_white_space(self) -> None:
        self.assertRules("feat: add the keyboard ", Rule.WHITESPACE)
        self.assertRules("feat: add the keyboard\t", Rule.WHITESPACE)
        self.assertRules("feat: add the keyboard\r", Rule.WHITESPACE)
        self.assertRules("feat: add the keyboard\N{NO-BREAK SPACE}", Rule.WHITESPACE)
        self.assertRules("feat: add the keyboard. ", Rule.PERIOD, Rule.WHITESPACE)

    def test_subjects_of_git(self) -> None:
        for subject in (
            "Merge branch 'feature' into dev",
            "Merge remote-tracking branch 'origin/dev'",
            "Merge pull request #12 from example/feature",
            "Merge tag 'v1.0.0'",
            'Revert "feat(usb): add the HID keyboard function"',
            "fixup! feat(usb): add the HID keyboard function",
            "squash! feat(usb): add the HID keyboard function",
            "amend! feat(usb): add the HID keyboard function",
        ):
            with self.subTest(subject):
                self.assertRules(subject, Rule.FORMAT)

    def test_scope_with_an_upper_case_letter(self) -> None:
        self.assertRules("feat(USB): add the keyboard", Rule.FORMAT)
        self.assertRules("feat(usbHost): add the keyboard", Rule.FORMAT)

    def test_scope_with_a_space(self) -> None:
        self.assertRules("feat(usb host): add the keyboard", Rule.FORMAT)
        self.assertRules("feat( usb): add the keyboard", Rule.FORMAT)
        self.assertRules("feat (usb): add the keyboard", Rule.FORMAT)

    def test_other_malformed_subjects(self) -> None:
        for subject in (
            "",
            "add the keyboard",
            " feat: add the keyboard",
            "feat : add the keyboard",
            "feat(): add the keyboard",
            "feat(-usb): add the keyboard",
            "feat(usb)(host): add the keyboard",
            "feat(us(b)): add the keyboard",
        ):
            with self.subTest(subject):
                self.assertRules(subject, Rule.FORMAT)

    def test_several_rules(self) -> None:
        self.assertRules("Feat: add the keyboard.", Rule.TYPE, Rule.PERIOD)
        self.assertRules("Feat(USB): add the keyboard", Rule.TYPE, Rule.FORMAT)
        self.assertRules("Merge branch 'feature' into dev ", Rule.FORMAT, Rule.WHITESPACE)
        self.assertRules("feat: " + "a" * 66 + ".", Rule.LENGTH, Rule.PERIOD)

    def test_subject_of_more_than_one_line(self) -> None:
        self.assertRules("feat: add the keyboard\nand the mouse", Rule.FORMAT)
        self.assertRules("Feat: add the keyboard\nand the mouse", Rule.TYPE, Rule.FORMAT)
        # A line feed counts as one character: git shows a space there.
        self.assertRules("feat: " + "a" * 30 + "\n" + "b" * 35, Rule.FORMAT)
        self.assertRules("feat: " + "a" * 30 + "\n" + "b" * 36, Rule.FORMAT, Rule.LENGTH)
        self.assertRules(
            "feat(usb): add the keyboard\n"
            "and rewrite the whole descriptor table, drop the old report format and more.",
            Rule.FORMAT,
            Rule.LENGTH,
            Rule.PERIOD,
        )

    def test_characters_that_are_not_printable(self) -> None:
        for subject, _ in UNPRINTABLE_SUBJECTS:
            with self.subTest(subject=subject):
                self.assertRules(subject, Rule.FORMAT)
        # A code point that is never assigned. Git does not store it in a commit: it
        # takes its bytes for Latin-1 text.
        self.assertRules("feat: add the \uffff keyboard", Rule.FORMAT)
        # White space at the end breaks only the white space rule.
        self.assertRules("feat: add the keyboard\N{NO-BREAK SPACE}", Rule.WHITESPACE)
        # The format rule is broken once, in however many ways.
        self.assertRules("feat:add the\tkeyboard\nand the mouse", Rule.FORMAT)
        self.assertRules(
            "Feat(USB): add the\N{ZERO WIDTH SPACE}keyboard.", Rule.TYPE, Rule.FORMAT, Rule.PERIOD
        )
        # A second line that is white space to Python but not to git, such as a form
        # feed, still breaks the format rule.
        self.assertRules("feat: add the keyboard\n\f", Rule.FORMAT, Rule.WHITESPACE)
        # In the type, the character breaks the type rule as well.
        self.assertRules("fe\N{ZERO WIDTH SPACE}at: add the keyboard", Rule.TYPE, Rule.FORMAT)

    def test_printable_characters_outside_ascii(self) -> None:
        for subject in (
            "docs: describe the caf\N{LATIN SMALL LETTER E WITH ACUTE} \N{CHECK MARK}",
            # The accent as a combining character of its own.
            "docs: describe the cafe\N{COMBINING ACUTE ACCENT}",
            "fix(usb): wait 10 \N{MICRO SIGN}s \N{EM DASH} not 10 ms",
        ):
            with self.subTest(subject):
                self.assertRules(subject)


class SubjectSourceTest(unittest.TestCase):
    """Which line is the subject, and how a finding prints it."""

    def test_commit_subject(self) -> None:
        for message, subject in (
            ("feat: add the keyboard\n\nThe body.\n", "feat: add the keyboard"),
            ("feat: add the keyboard", "feat: add the keyboard"),
            ("feat: add the keyboard \n", "feat: add the keyboard "),
            ("\nfeat: add the keyboard\n", ""),
            ("# feat: add the keyboard\n", "# feat: add the keyboard"),
            (
                "feat: add\N{LINE SEPARATOR}the\rkeyboard\n",
                "feat: add\N{LINE SEPARATOR}the\rkeyboard",
            ),
            ("", ""),
            # Git takes the text up to the first blank line as the subject.
            (
                "feat: add the keyboard\nand the mouse\n\nThe body.\n",
                "feat: add the keyboard\nand the mouse",
            ),
            # A line of white space is blank, but a form feed is not white space to git.
            ("feat: add the keyboard\n \t\r\nThe body.\n", "feat: add the keyboard"),
            ("feat: add the keyboard\n\f\n\nThe body.\n", "feat: add the keyboard\n\f"),
            ("feat: add the keyboard\r\n\r\nThe body.\r\n", "feat: add the keyboard\r"),
            (" \nfeat: add the keyboard\n", " "),
        ):
            with self.subTest(message=message):
                self.assertEqual(check_commits.commit_subject(message), subject)

    def test_message_file_subject(self) -> None:
        for text, subject in (
            ("# A comment\n\n#\nfeat: add the keyboard\n# More\n", "feat: add the keyboard"),
            ("feat: add the keyboard", "feat: add the keyboard"),
            (" # indented, so not a comment\n", " # indented, so not a comment"),
            ("\n# Only comments\n\n", ""),
            ("", ""),
            # Git strips its white space from the end of every line, a CR included.
            ("feat(usb): add the keyboard\r\n\r\nThe body.\r\n", "feat(usb): add the keyboard"),
            ("feat(usb): add the keyboard \t\n", "feat(usb): add the keyboard"),
            ("   \nfeat(usb): add the keyboard\n", "feat(usb): add the keyboard"),
            ("\r\n# A comment\r\nfeat(usb): add the keyboard\r\n", "feat(usb): add the keyboard"),
            # Other white space stays.
            (
                "feat: add the keyboard\N{NO-BREAK SPACE}\n",
                "feat: add the keyboard\N{NO-BREAK SPACE}",
            ),
            ("feat: add the keyboard\f\n", "feat: add the keyboard\f"),
            # Git drops the comment lines, so a subject goes on after one.
            (
                "feat: add the keyboard\n# A comment\nand the mouse\n\nThe body.\n",
                "feat: add the keyboard\nand the mouse",
            ),
            # With --verbose git drops the scissors line and every line below it.
            (
                f"feat: add the keyboard\n{SCISSORS_LINE}\n# More\ndiff --git a/a.txt b/a.txt\n",
                "feat: add the keyboard",
            ),
            (f"{SCISSORS_LINE}\nfeat: add the keyboard\n", ""),
        ):
            with self.subTest(text=text):
                self.assertEqual(check_commits.message_file_subject(text), subject)

    def test_printable(self) -> None:
        # Printable letters and symbols stay as they are.
        accented = "docs: describe the caf\N{LATIN SMALL LETTER E WITH ACUTE} \N{CHECK MARK}"
        self.assertEqual(check_commits.printable(accented), accented)
        # Control and format characters are escaped, so a finding stays one plain line.
        hidden = "feat: a\tb\rc\x1b[2J\N{RIGHT-TO-LEFT OVERRIDE}d"
        self.assertEqual(check_commits.printable(hidden), "feat: a\\tb\\rc\\x1b[2J\\u202ed")


class RangeTest(RepositoryTestCase):
    """Ranges of commits without merges."""

    def setUp(self) -> None:
        super().setUp()
        self.first = self.repo.commit("feat: add the first part\n")

    def test_good_commits(self) -> None:
        second = self.repo.commit(
            "fix(usb): repair the first part\n\nThe body says why.\n", self.first
        )
        third = self.repo.commit("docs: describe the parts\n", second)
        self.assertCheck(["--base", self.first, "--head", third], 0, "2 commits checked")

    def test_one_bad_commit(self) -> None:
        second = self.repo.commit("fix: repair the first part\n", self.first)
        bad = self.repo.commit("Docs: describe the parts\n", second)
        fourth = self.repo.commit("test: cover the parts\n", bad)
        self.assertCheck(
            ["--base", self.first, "--head", fourth],
            1,
            f"{self.repo.short(bad)} type: Docs: describe the parts",
            "1 finding, 3 commits checked",
        )

    def test_findings_follow_the_history(self) -> None:
        second = self.repo.commit("Add the second part\n", self.first)
        third = self.repo.commit("feat: add the third part.\n", second)
        self.assertCheck(
            ["--base", self.first, "--head", third],
            1,
            f"{self.repo.short(second)} format: Add the second part",
            f"{self.repo.short(third)} period: feat: add the third part.",
            "2 findings, 2 commits checked",
        )

    def test_empty_range(self) -> None:
        second = self.repo.commit("feat: add the second part\n", self.first)
        self.assertCheck(["--base", second, "--head", second], 0, "0 commits checked")
        self.assertCheck(["--base", second, "--head", self.first], 0, "0 commits checked")

    def test_all_zero_base(self) -> None:
        root = self.repo.commit("Initial commit\n")
        second = self.repo.commit("feat: add the second part\n", root)
        for base in (NULL_HASH, "0" * 64, "0000000"):
            with self.subTest(base):
                self.assertCheck(
                    ["--base", base, "--head", second],
                    1,
                    f"{self.repo.short(root)} format: Initial commit",
                    "1 finding, 2 commits checked",
                )
        self.assertCheck(["--base", root, "--head", second], 0, "1 commit checked")

    def test_unknown_revision(self) -> None:
        self.assertError(
            ["--base", "no-such-revision", "--head", self.first], "--base 'no-such-revision'"
        )
        self.assertError(
            ["--base", self.first, "--head", "no-such-revision"], "--head 'no-such-revision'"
        )
        self.assertError(["--base", self.first, "--head", NULL_HASH], f"--head '{NULL_HASH}'")
        self.assertError(
            ["--base", self.first, "--head", self.repo.empty_tree], f"'{self.repo.empty_tree}'"
        )
        self.assertError(["--base=", "--head", self.first], "--base ''")

    def test_revision_that_looks_like_an_option(self) -> None:
        self.assertError(["--base=--output=leak", "--head", self.first], "'--output=leak'")
        self.assertFalse((self.repo.path / "leak").exists())

    def test_subject_as_recorded(self) -> None:
        trailing = self.repo.commit("feat: add the second part \n\nThe body.\n", self.first)
        leading = self.repo.commit("\nfeat: add the third part\n", trailing)
        self.assertCheck(
            ["--base", self.first, "--head", leading],
            1,
            f"{self.repo.short(trailing)} whitespace: feat: add the second part ",
            f"{self.repo.short(leading)} format: ",
            "2 findings, 2 commits checked",
        )

    def test_control_characters_are_escaped(self) -> None:
        second = self.repo.commit("feat: add the\rkeyboard\x1b[2J.\n", self.first)
        short = self.repo.short(second)
        self.assertCheck(
            ["--base", self.first, "--head", second],
            1,
            f"{short} format: feat: add the\\rkeyboard\\x1b[2J.",
            f"{short} period: feat: add the\\rkeyboard\\x1b[2J.",
            "2 findings, 1 commit checked",
        )

    def test_characters_that_are_not_printable(self) -> None:
        for subject, shown in UNPRINTABLE_SUBJECTS:
            with self.subTest(subject=subject):
                second = self.repo.commit(f"{subject}\n\nThe body.\n", self.first)
                self.assertCheck(
                    ["--base", self.first, "--head", second],
                    1,
                    f"{self.repo.short(second)} format: {shown}",
                    "1 finding, 1 commit checked",
                )
        # White space at the end breaks only the white space rule, and printable
        # characters outside ASCII break none.
        trailing = self.repo.commit("feat: add the keyboard\N{NO-BREAK SPACE}\n", self.first)
        accented = self.repo.commit(
            "docs: describe the caf\N{LATIN SMALL LETTER E WITH ACUTE} \N{CHECK MARK}\n", trailing
        )
        self.assertCheck(
            ["--base", self.first, "--head", accented],
            1,
            f"{self.repo.short(trailing)} whitespace: feat: add the keyboard\\xa0",
            "1 finding, 2 commits checked",
        )

    def test_subject_of_more_than_one_line(self) -> None:
        long = self.repo.commit(
            "feat(usb): add the keyboard\n"
            "and rewrite the whole descriptor table, drop the old report format and more.\n"
            "\n"
            "The body.\n",
            self.first,
        )
        # Git takes the text up to the first blank line as the subject.
        self.assertEqual(
            self.repo.git("log", "-1", "--format=%s", long),
            "feat(usb): add the keyboard "
            "and rewrite the whole descriptor table, drop the old report format and more.",
        )
        joined = self.repo.commit("docs: describe it\nMerge branch 'side' into dev\n", long)
        # A line of white space is blank, so this subject is one line.
        good = self.repo.commit("docs: describe the keyboard\n \t\nThe body.\n", joined)
        short = self.repo.short(long)
        subject = (
            "feat(usb): add the keyboard\\n"
            "and rewrite the whole descriptor table, drop the old report format and more."
        )
        self.assertCheck(
            ["--base", self.first, "--head", good],
            1,
            f"{short} format: {subject}",
            f"{short} length: {subject}",
            f"{short} period: {subject}",
            f"{self.repo.short(joined)} format: docs: describe it\\nMerge branch 'side' into dev",
            "4 findings, 3 commits checked",
        )

    def test_replaced_commit_is_checked_as_recorded(self) -> None:
        bad = self.repo.commit("Bad subject\n", self.first)
        replacement = self.repo.commit("feat: look fine\n", self.first)
        self.repo.git("replace", bad, replacement)
        # Git itself now shows the replacement in place of the commit.
        self.assertEqual(self.repo.git("log", "-1", "--format=%s", bad), "feat: look fine")
        self.assertCheck(
            ["--base", self.first, "--head", bad],
            1,
            f"{self.repo.short(bad)} format: Bad subject",
            "1 finding, 1 commit checked",
        )

    def test_message_with_a_nul_character(self) -> None:
        # Git log prints the message up to the NUL character, as git shows it,
        # and the fields of the next commit stay in place.
        second = self.repo.commit_literally(
            "feat: add the second part\0. A tail with a final period.\n", self.first
        )
        third = self.repo.commit("Add the third part\n", second)
        self.assertCheck(
            ["--base", self.first, "--head", third],
            1,
            f"{self.repo.short(third)} format: Add the third part",
            "1 finding, 2 commits checked",
        )

    def test_shallow_repository(self) -> None:
        second = self.repo.commit("feat: add the second part\n", self.first)
        self.repo.git("update-ref", "refs/heads/main", second)
        clone = self.root / "clone"
        self.repo.git("clone", "--quiet", "--depth=1", f"file://{self.repo.path}", str(clone))
        result = self.run_check(clone, "--base", NULL_HASH, "--head", second)
        self.assertUsageOrGitError(result, "shallow")


class MergeTest(RepositoryTestCase):
    """The sign-off of merge commits."""

    def setUp(self) -> None:
        super().setUp()
        self.base = self.repo.commit("feat: add the base\n")
        self.main = self.repo.commit("fix: repair the base\n", self.base)
        self.side = self.repo.commit("feat: add the side part\n", self.base)

    def merge(self, message: str, *more_parents: str) -> str:
        """Record a merge of the main and the side commit; return its hash."""
        return self.repo.commit(message, self.main, self.side, *more_parents)

    def range(self, head: str) -> list[str]:
        """Return the arguments that check everything above the base up to head."""
        return ["--base", self.base, "--head", head]

    def test_merge_without_sign_off(self) -> None:
        merge = self.merge("chore: merge the side part\n")
        self.assertCheck(
            self.range(merge),
            1,
            f"{self.repo.short(merge)} merge sign-off: chore: merge the side part",
            "1 finding, 3 commits checked",
        )

    def test_merge_signed_off_by_its_committer(self) -> None:
        merge = self.merge(f"chore: merge the side part\n\nSigned-off-by: {COMMITTER}\n")
        self.assertCheck(self.range(merge), 0, "3 commits checked")

    def test_merge_signed_off_by_its_committer_and_others(self) -> None:
        merge = self.merge(
            "chore: merge the side part\n\n"
            f"Signed-off-by: {AUTHOR}\nSigned-off-by: {COMMITTER}\nSigned-off-by: {SOMEBODY_ELSE}\n"
        )
        self.assertCheck(self.range(merge), 0, "3 commits checked")

    def test_merge_signed_off_only_by_somebody_else(self) -> None:
        for signer in (SOMEBODY_ELSE, AUTHOR):
            with self.subTest(signer):
                merge = self.merge(f"chore: merge the side part\n\nSigned-off-by: {signer}\n")
                self.assertCheck(
                    self.range(merge),
                    1,
                    f"{self.repo.short(merge)} merge sign-off: chore: merge the side part",
                    "1 finding, 3 commits checked",
                )

    def test_merge_sign_off_compared_exactly(self) -> None:
        for trailer in (
            "Signed-off-by: test committer <committer@example.com>",
            "Signed-off-by: Test Committer <Committer@example.com>",
            "Signed-off-by: Test  Committer <committer@example.com>",
            "Signed-off-by: Test Committer committer@example.com",
            "signed-off-by: Test Committer <committer@example.com>",
            "Signed-off-by Test Committer <committer@example.com>",
        ):
            with self.subTest(trailer):
                merge = self.merge(f"chore: merge the side part\n\n{trailer}\n")
                self.assertCheck(
                    self.range(merge),
                    1,
                    f"{self.repo.short(merge)} merge sign-off: chore: merge the side part",
                    "1 finding, 3 commits checked",
                )

    def test_merge_sign_off_outside_the_trailers(self) -> None:
        for message in (
            f"chore: merge the side part\n\nSigned-off-by: {COMMITTER}\n\nA paragraph after it.\n",
            f"chore: merge, Signed-off-by: {COMMITTER}\n",
        ):
            with self.subTest(message=message):
                merge = self.merge(message)
                subject = message.split("\n", 1)[0]
                self.assertCheck(
                    self.range(merge),
                    1,
                    f"{self.repo.short(merge)} merge sign-off: {subject}",
                    "1 finding, 3 commits checked",
                )

    def test_merge_sign_off_after_a_nul_character(self) -> None:
        # Git log prints the message up to the NUL character, so the trailer
        # after it is not seen, as git does not show it.
        merge = self.repo.commit_literally(
            f"chore: merge the side part\0\n\nSigned-off-by: {COMMITTER}\n", self.main, self.side
        )
        self.assertCheck(
            self.range(merge),
            1,
            f"{self.repo.short(merge)} merge sign-off: chore: merge the side part",
            "1 finding, 3 commits checked",
        )

    def test_merge_with_a_bad_subject_and_a_good_sign_off(self) -> None:
        merge = self.merge(f"Merge branch 'side'\n\nSigned-off-by: {COMMITTER}\n")
        self.assertCheck(
            self.range(merge),
            1,
            f"{self.repo.short(merge)} format: Merge branch 'side'",
            "1 finding, 3 commits checked",
        )

    def test_merge_with_a_bad_subject_and_no_sign_off(self) -> None:
        merge = self.merge("Merge branch 'side'\n")
        short = self.repo.short(merge)
        self.assertCheck(
            self.range(merge),
            1,
            f"{short} format: Merge branch 'side'",
            f"{short} merge sign-off: Merge branch 'side'",
            "2 findings, 3 commits checked",
        )

    def test_merge_of_three_parents(self) -> None:
        third = self.repo.commit("feat: add a third part\n", self.base)
        unsigned = self.merge("chore: merge the parts\n", third)
        self.assertCheck(
            self.range(unsigned),
            1,
            f"{self.repo.short(unsigned)} merge sign-off: chore: merge the parts",
            "1 finding, 4 commits checked",
        )
        signed = self.merge(f"chore: merge the parts\n\nSigned-off-by: {COMMITTER}\n", third)
        self.assertCheck(self.range(signed), 0, "4 commits checked")


class GitMergeTest(RepositoryTestCase):
    """A merge commit made by git merge --signoff."""

    def test_merge_signed_off_by_git(self) -> None:
        git = self.repo.git
        git("commit", "--quiet", "--allow-empty", "--message=feat: add the base")
        base = git("rev-parse", "HEAD")
        git("switch", "--quiet", "--create", "side")
        git("commit", "--quiet", "--allow-empty", "--message=feat: add the side part")
        git("switch", "--quiet", "main")
        git("commit", "--quiet", "--allow-empty", "--message=fix: repair the base")
        git(
            "merge",
            "--quiet",
            "--no-ff",
            "--no-edit",
            "--signoff",
            "--message=chore: merge the side part",
            "side",
        )
        head = git("rev-parse", "HEAD")
        self.assertEqual(git("show", "--no-patch", "--format=%P", head).count(" "), 1)
        self.assertCheck(["--base", base, "--head", head], 0, "3 commits checked")


class MessageFileTest(ScratchTestCase):
    """The --message-file mode, as a commit-msg hook calls it."""

    def check_message(self, content: bytes) -> subprocess.CompletedProcess[str]:
        """Write a commit message file and check it by a relative path, as git passes it."""
        (self.outside / "COMMIT_EDITMSG").write_bytes(content)
        return self.run_check(self.outside, "--message-file", "COMMIT_EDITMSG")

    def test_comment_lines(self) -> None:
        result = self.check_message(
            b"# Please enter the commit message for your changes. Lines starting\n"
            b"# with '#' will be ignored, and an empty message aborts the commit.\n"
            b"\n"
            b"feat(usb): add the HID keyboard function\n"
            b"\n"
            b"The body explains the change.\n"
            b"#\n"
            b"# On branch dev\n"
        )
        self.assertOutput(result, 0, "1 message checked")

    def test_bad_subject_after_comment_lines(self) -> None:
        result = self.check_message(b"# A comment\n\nAdd the keyboard.\n# Another comment\n")
        self.assertOutput(
            result,
            1,
            "format: Add the keyboard.",
            "period: Add the keyboard.",
            "2 findings, 1 message checked",
        )

    def test_no_subject(self) -> None:
        result = self.check_message(b"# Only a comment\n\n")
        self.assertOutput(result, 1, "format: ", "1 finding, 1 message checked")

    def test_white_space_that_git_strips(self) -> None:
        for content in (
            b"feat(usb): add the keyboard\r\n\r\nThe body.\r\n",
            b"feat(usb): add the keyboard \n\nThe body.\n",
            b"   \nfeat(usb): add the keyboard\n",
            b"\r\n# A comment\r\nfeat(usb): add the keyboard\r\n",
        ):
            with self.subTest(content=content):
                self.assertOutput(self.check_message(content), 0, "1 message checked")

    def test_white_space_that_git_keeps(self) -> None:
        result = self.check_message("feat: add the keyboard\N{NO-BREAK SPACE}\n".encode())
        self.assertOutput(
            result, 1, "whitespace: feat: add the keyboard\\xa0", "1 finding, 1 message checked"
        )

    def test_characters_that_are_not_printable(self) -> None:
        # Git keeps them: its clean-up strips white space only at the end of a line.
        for subject, shown in UNPRINTABLE_SUBJECTS:
            with self.subTest(subject=subject):
                result = self.check_message(f"# A comment\n{subject}\n\nThe body.\n".encode())
                self.assertOutput(result, 1, f"format: {shown}", "1 finding, 1 message checked")
        result = self.check_message(
            "docs: describe the caf\N{LATIN SMALL LETTER E WITH ACUTE} \N{CHECK MARK}\n".encode()
        )
        self.assertOutput(result, 0, "1 message checked")

    def test_subject_of_two_lines(self) -> None:
        result = self.check_message(
            b"# A comment\n"
            b"feat(usb): add the keyboard\n"
            b"and rewrite the whole descriptor table, drop the old report format and more.\n"
            b"\n"
            b"The body.\n"
        )
        subject = (
            "feat(usb): add the keyboard\\n"
            "and rewrite the whole descriptor table, drop the old report format and more."
        )
        self.assertOutput(
            result,
            1,
            f"format: {subject}",
            f"length: {subject}",
            f"period: {subject}",
            "3 findings, 1 message checked",
        )

    def test_subjects_for_a_later_fold(self) -> None:
        # The message files of git commit --fixup, --squash and --fixup=amend: or reword:,
        # as the hook reads them. Git writes the subject, which is not checked.
        comments = (
            "# Please enter the commit message for your changes. Lines starting\n"
            "# with '#' will be ignored, and an empty message aborts the commit.\n"
        )
        for text in (
            "fixup! feat(usb): add the keyboard\n",
            f"squash! feat(usb): add the keyboard\n\n{comments}",
            f"amend! feat(usb): add the keyboard\n\nfeat(usb): add the keyboard\n\n{comments}",
            # The prefix may make a subject longer than the length rule allows.
            f"amend! feat: {'a' * 66}\n\nfeat: {'a' * 66}\n\n{comments}",
        ):
            with self.subTest(text=text):
                self.assertOutput(self.check_message(text.encode()), 0, "1 message checked")

    def test_subjects_like_those_for_a_later_fold(self) -> None:
        for subject, rule in (
            ("Fixup! feat(usb): add the keyboard", Rule.FORMAT),
            ("fixup!feat(usb): add the keyboard", Rule.FORMAT),
            ("fixup: feat(usb): add the keyboard", Rule.TYPE),
            (" fixup! feat(usb): add the keyboard", Rule.FORMAT),
            ("Squash! feat(usb): add the keyboard", Rule.FORMAT),
            ("amend!feat(usb): add the keyboard", Rule.FORMAT),
        ):
            with self.subTest(subject):
                result = self.check_message(f"{subject}\n".encode())
                self.assertOutput(result, 1, f"{rule}: {subject}", "1 finding, 1 message checked")

    def test_unreadable_file(self) -> None:
        result = self.run_check(self.outside, "--message-file", "missing")
        self.assertUsageOrGitError(result, "'missing'")
        result = self.check_message(b"feat: add the \xff keyboard\n")
        self.assertUsageOrGitError(result, "'COMMIT_EDITMSG'", "UTF-8")


class CommitMsgHookTest(RepositoryTestCase):
    """The --message-file mode as the commit-msg hook of git commit, with an editor."""

    def setUp(self) -> None:
        super().setUp()
        hook = self.repo.path / ".git" / "hooks" / "commit-msg"
        hook.parent.mkdir(exist_ok=True)
        command = shlex.join([sys.executable, str(SCRIPT), "--message-file"])
        hook.write_text(f'#!/bin/sh\nexec {command} "$1"\n')
        hook.chmod(0o755)
        editor = self.root / "editor.py"
        editor.write_text(EDITOR)
        self.typed = self.root / "typed"
        self.environment["GIT_EDITOR"] = shlex.join([sys.executable, str(editor), str(self.typed)])
        self.repo.git("commit", "--quiet", "--allow-empty", "--message=chore: start")

    def commit(self, typed: bytes, *options: str) -> subprocess.CompletedProcess[str]:
        """Run git commit while the editor types text; return its status and output."""
        self.typed.write_bytes(typed)
        return self.run_command(
            self.repo.path, "git", "commit", "--quiet", "--allow-empty", *options
        )

    def assertHook(
        self, result: subprocess.CompletedProcess[str], status: int, *lines: str
    ) -> None:
        """Assert the status of git commit and the output of the hook.

        Git sends the standard output of a hook to its standard error.
        """
        expected = "".join(f"{line}\n" for line in lines)
        self.assertEqual((result.returncode, result.stdout, result.stderr), (status, "", expected))

    def test_message_that_git_cleans_up(self) -> None:
        for typed in (
            b"feat(usb): add the keyboard\r\n\r\nThe body.\r\n",
            b"feat(usb): add the keyboard \n",
            b"   \nfeat(usb): add the keyboard\n",
            b"\r\n# A comment\r\nfeat(usb): add the keyboard\r\n",
        ):
            with self.subTest(typed=typed):
                self.assertHook(self.commit(typed), 0, "1 message checked")
                recorded = self.repo.git("log", "-1", "--format=%B")
                self.assertEqual(recorded.split("\n", 1)[0], "feat(usb): add the keyboard")
                self.assertCheck(["--base", "HEAD~1", "--head", "HEAD"], 0, "1 commit checked")

    def test_subject_of_two_lines(self) -> None:
        typed = (
            b"feat(usb): add the keyboard\n"
            b"and rewrite the whole descriptor table, drop the old report format and more.\n"
            b"\n"
            b"The body.\n"
        )
        subject = (
            "feat(usb): add the keyboard\\n"
            "and rewrite the whole descriptor table, drop the old report format and more."
        )
        findings = [f"format: {subject}", f"length: {subject}", f"period: {subject}"]
        self.assertHook(self.commit(typed), 1, *findings, "3 findings, 1 message checked")
        # Made without the hook, the commit has the same findings.
        self.assertHook(self.commit(typed, "--no-verify"), 0)
        short = self.repo.short("HEAD")
        self.assertCheck(
            ["--base", "HEAD~1", "--head", "HEAD"],
            1,
            *(f"{short} {finding}" for finding in findings),
            "3 findings, 1 commit checked",
        )

    def test_verbose_commit(self) -> None:
        (self.repo.path / "a.txt").write_text("one\n")
        self.repo.git("add", "a.txt")
        self.assertHook(
            self.commit(b"feat: add the first file", "--verbose"), 0, "1 message checked"
        )
        # Git wrote the diff below the scissors line, right after the comment lines.
        written = self.typed.with_suffix(".seen").read_text()
        self.assertIn(f"\n{SCISSORS_LINE}\n", written)
        self.assertIn("\ndiff --git a/a.txt b/a.txt\n", written)
        self.assertEqual(self.repo.git("log", "-1", "--format=%B"), "feat: add the first file")

    def test_verbose_commit_with_a_subject_of_two_lines(self) -> None:
        (self.repo.path / "a.txt").write_text("one\n")
        self.repo.git("add", "a.txt")
        self.assertHook(
            self.commit(b"feat: add the first file\nand more", "--verbose"),
            1,
            "format: feat: add the first file\\nand more",
            "1 finding, 1 message checked",
        )

    def commit_and_fold(self, subject: str, option: str) -> str:
        """Commit a subject, then a commit to fold into it later; return the second hash.

        The hook checks both. Git commit writes the message of the second, and
        the editor, which git runs for all but --fixup, types nothing into it.
        """
        self.assertHook(self.commit(f"{subject}\n".encode()), 0, "1 message checked")
        self.assertHook(self.commit(b"", option), 0, "1 message checked")
        return self.repo.git("rev-parse", "HEAD")

    def test_commits_for_a_later_fold(self) -> None:
        for option, prefix in FOLD_OPTIONS:
            with self.subTest(option):
                fold = self.commit_and_fold("feat(usb): add the keyboard", option)
                subject = f"{prefix} feat(usb): add the keyboard"
                self.assertEqual(self.repo.git("log", "-1", "--format=%s", fold), subject)
                # The check of the range refuses the commit: it must be folded before a push.
                self.assertCheck(
                    ["--base", "HEAD~1", "--head", "HEAD"],
                    1,
                    f"{self.repo.short(fold)} format: {subject}",
                    "1 finding, 1 commit checked",
                )

    def test_commits_folded_with_autosquash(self) -> None:
        start = self.repo.git("rev-parse", "HEAD")
        subjects = [
            "feat(usb): add the keyboard",
            "feat(usb): add the mouse",
            "docs: describe the keyboard",
            "docs: describe the mouse",
        ]
        for subject, (option, _) in zip(subjects, FOLD_OPTIONS, strict=True):
            self.commit_and_fold(subject, option)
        # Git runs the editor for the message of the squash: it types nothing.
        self.typed.write_bytes(b"")
        self.environment["GIT_SEQUENCE_EDITOR"] = "true"
        self.repo.git("rebase", "--quiet", "--interactive", "--autosquash", start)
        folded = self.repo.git("log", "--reverse", "--format=%s", f"{start}..HEAD")
        self.assertEqual(folded.split("\n"), subjects)
        self.assertCheck(["--base", start, "--head", "HEAD"], 0, "4 commits checked")


class CommandLineTest(ScratchTestCase):
    """Usage errors, and a check outside a repository."""

    def test_usage_errors(self) -> None:
        for arguments in (
            [],
            ["--base", "main"],
            ["--head", "main"],
            ["--message-file", "COMMIT_EDITMSG", "--base", "main"],
            ["--message-file", "COMMIT_EDITMSG", "--base", "main", "--head", "main"],
            ["--base", "main", "--head", "main", "main"],
            ["--base", "--head", "main"],
            ["--mess", "COMMIT_EDITMSG"],
        ):
            with self.subTest(arguments=arguments):
                result = self.run_check(self.outside, *arguments)
                self.assertUsageOrGitError(result, "usage:")

    def test_not_a_repository(self) -> None:
        result = self.run_check(self.outside, "--base", NULL_HASH, "--head", "main")
        self.assertUsageOrGitError(result, "--head 'main'")


if __name__ == "__main__":
    unittest.main()
