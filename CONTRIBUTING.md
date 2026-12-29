<!--
Copyright (c) 2026 Anastasios Kaltakis
SPDX-License-Identifier: Apache-2.0
-->

# Contributing

A change reaches `dev` through a pull request from a topic branch, and a maintainer merges
it.

## Branches

| Branch | Purpose | Pull request target |
|---|---|---|
| `dev` | Development and integration; the default branch | |
| Topic branches | One focused change, started from `dev` | `dev` |
| `release/<version>` | Release preparation, started from `dev` | `main` |
| `hotfix/<name>` | Urgent repair of a release, started from `main` | `main` |
| `main` | Released states only; it starts with the first release. What reaches it comes back to `dev` through a topic branch that starts from `main` and is merged without a rebase | |

Topic prefixes: `feature/`, `fix/`, `docs/`, `style/`, `refactor/`, `perf/`, `test/`,
`build/`, `ci/`, `chore/`. Use lower-case names, for example `feature/hid-keyboard`.

```sh
git switch dev
git pull --ff-only origin dev
git switch -c feature/example
```

In the workspace that the [README](README.md) sets up, `origin` is this repository. If you
cannot push to it, fork it on GitHub, add your fork as a second remote and push the topic
branch there:

```sh
git remote add fork https://github.com/<your-account>/plugnpwn-firmware
git push -u fork feature/example
```

Then open a pull request from the topic branch to `dev`.

To answer review comments, change the commits concerned instead of adding commits on top
(`git commit --amend`, or `git rebase -i origin/dev`), and push again with
`git push --force-with-lease`. CI rejects the subjects that `git commit --fixup` and
`--squash` write, although the `commit-msg` hook below lets them pass: fold such a commit
with `git rebase -i --autosquash origin/dev` before you push.

To bring a topic branch up to date, rebase it onto `dev` and push it again:

```sh
git fetch origin
git rebase origin/dev
git push --force-with-lease
```

Do not merge `dev` into it, by hand or with the merge option of GitHub's "Update branch"
button: a topic branch holds only the commits of its change. Such a merge also gets the
subject that git or GitHub writes for it, which CI rejects.

A maintainer merges a pull request locally, with a merge commit, and pushes `dev`; GitHub
then shows the pull request as merged. Squash and rebase merging are not used, so every
commit reaches `dev` as it was reviewed, with its author and its sign-off. `dev` and `main`
are never rebased or force-pushed.

## Commits

One logical change per commit. Every commit builds and passes its tests on its own.

The subject follows [Conventional Commits](https://www.conventionalcommits.org/en/v1.0.0/):

```text
feat(usb): add the HID keyboard function
fix(boards): correct the polarity of the status LED
docs: describe the build
```

- Types: `feat`, `fix`, `docs`, `style`, `refactor`, `perf`, `test`, `build`, `ci`, `chore`,
  `revert`. A lower-case scope and a `!` for a breaking change are optional.
- Imperative mood, at most 72 characters, no final period and no white space at the end.
  Only printable characters: no tab or other control character, no space other than the
  plain space, and no invisible character such as a zero-width space.
- A revert has the subject `revert: <what is undone>`, usually the subject of the reverted
  commit, shortened if it would exceed 72 characters, and names the reverted commit in its
  body. Edit the subject that `git revert` proposes: CI rejects it, and the `commit-msg`
  hook below does not see it unless the revert stops on a conflict.
- The body says in plain English what changes, why this way and how it was tested.

To check the subject of each commit as you write it, install the commit check,
`scripts/check_commits.py`, as the `commit-msg` hook of your clone. Do it with the virtual
environment of the workspace active, so that the hook uses its Python and not an older one
of the system: the script supports Python 3.12 and later, like Zephyr.

```sh
printf '#!/bin/sh\nexec "%s" scripts/check_commits.py --message-file "$1"\n' "$(command -v python3)" > .git/hooks/commit-msg
chmod +x .git/hooks/commit-msg
```

A merge commit follows the same subject rules. A maintainer brings `dev` up to date, fetches
the head of the pull request, merges it and pushes `dev`. The `+` lets the fetch replace a
head fetched before the contributor's last push:

```sh
git switch dev
git pull --ff-only origin dev
git fetch origin +pull/<number>/head:feature/example
git merge --no-ff --signoff feature/example -m "feat(usb): add the HID keyboard function"
git push origin dev
```

## Sign-off

Every commit carries a `Signed-off-by` line with your name and e-mail address:

```sh
git commit -s
```

With that line you certify the
[Developer Certificate of Origin 1.1](https://developercertificate.org/). In short: you
have the right to submit the change under the licence named in its files, and you accept
that the change and your sign-off, with your name and e-mail address, are public and stay
on record indefinitely. Read the full text before your first sign-off.

CI checks the lines: one `Signed-off-by` line must repeat the name and e-mail address of the
commit's author exactly, every such line must have the form `Name <address>`, and the
author's address cannot be a GitHub no-reply address. A merge commit carries the sign-off
of the person who made it.

## Licence of contributions

The repository is licensed under Apache-2.0, and contributions are accepted under the same
licence. A new file starts with a copyright line and the licence identifier, in the comment
syntax of the file and after a `#!` line if it has one:

```text
# Copyright (c) 2026 Your Name
# SPDX-License-Identifier: Apache-2.0
```

The exceptions are a `VERSION` file, which holds only its version fields, as Zephyr's own
`VERSION` files do, and a JSON file, which has no place for a comment.

## Workflows

A workflow names every action by its full commit id, with the version in a comment, for
example `actions/checkout@3d3c42e5aac5ba805825da76410c181273ba90b1 # v7.0.1`.

## Before a pull request

Run these in the repository, with the virtual environment of the workspace active:

```sh
west twister -T app -T bringup -T tests --integration
python3 scripts/check_board_contract.py $(find twister-out -path '*/zephyr/zephyr.elf')
python3 scripts/vm_vectors.py run --sanitize
west twister -T ../zephyr/tests/drivers/sdhc/rpi_pico_pio -p qemu_cortex_m3 \
  -p rpi_pico2/rp2350a/m33_0 -p rpi_pico/rp2040 --integration -O twister-out-sdhc
python3 scripts/check_sdhc_tests.py twister-out-sdhc/twister.json
python3 -m unittest discover -s scripts -p 'test_*.py'
python3 scripts/check_commits.py --base origin/dev --head HEAD
```

`origin` is the remote of this repository: fetch it first, and if your clone names it
differently, use that name. CI runs the same checks on every pull request, together with
the check of the sign-off. The commit check covers only the sign-off of merge commits;
this lists the author and the sign-offs of every other commit, as CI compares them:

```sh
git log --no-merges --format='%h %an <%ae>%n%(trailers:key=Signed-off-by)' origin/dev..HEAD
```

`check_board_contract.py` reads, for each image built for the board, the generated
devicetree header, `.config` and `CMakeCache.txt` of its build and checks the values that
the board fixes: the PLLs, the pads and pins of the microSD socket and of the LED, the SD bus
and the card detect, the button's times, the chip's own regulator, and some options of every
image of the board and of the application's image. The script states these values a second
time. The card detect's and the button's times, the bus current and the size of the mass
storage buffer are checked against bounds; every other value is stated exactly, so a change
of one of those fails the check until the script states the new value too.

CI also checks the Zephyr revision that `west.yml` pins: it must be a tag of the repository
that the manifest names for Zephyr, or a commit that one of its tags points at.

The twister call with `-O twister-out-sdhc` runs the tests of the SD host driver in the
pinned Zephyr tree, which the first twister call does not reach. Twister exits with status 0
when it selects nothing, so `check_sdhc_tests.py` reads the report of the call and fails
unless the driver's logic tests passed on `qemu_cortex_m3` and each of its three builds was
built.

The build workflow keeps the files of its twister calls as an artifact of the run,
`twister-<run>-<attempt>`, also when a call failed: the reports and `twister.log` of each call,
the `build.log` of every configuration, and the `handler.log`, `handler_stderr.log` and
`qemu.stdout` of every configuration that ran. In the artifact `twister-out` is the later of
the two calls for the repository's own directories, the one for `tests` when both ran, and
`twister-out.1` the call before it, the one for `app` and `bringup`. `twister-out-sdhc` is
the call for the SD host driver's tests, which runs only when every step before it passed.

When a pull request starts its runs for a new push to its branch, its runs for the push before
it that have not finished are cancelled. A build run that is cancelled while it runs keeps the
files written until then as its artifact. GitHub starts no run for a pull request that
conflicts with its target branch until the branch of the pull request is rebased onto it and
pushed.
