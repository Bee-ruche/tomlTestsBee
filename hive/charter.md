# The charter of Bee-ruche/tomlTestsBee

A pilot of the bugs level of the hive's `tests` judge, on a trial library. Not for use elsewhere.

## The goal

- Progress: one more input on which the sanitizers report a bug of the library; or one more case that covers, in
  one function of `lib/toml.c`, at least 2 lines or 2 branches no case covers and kills a mutant no case kills.
- A machine checks it: the hive's `tests` judge, with its bugs level (`bee/tests/project.json`).
- The right to publish: the library was written for this pilot, under the MIT licence (`LICENSE`).
- Who takes part: by invitation, the architect's account alone.

## Where the work is (25 December 2026)

- `lib/toml.c` is one draft by a small AI model, from the interface in `lib/toml.h`. A few flaws were then put in on purpose, by a hand that told nobody where.
- Three starting cases: one key, one `#get` of a key in a table, a key defined twice.
- `lib/toml.h` says what the library should do. A wrong answer that no sanitizer reports is no bug the judge takes here:
  the manifest names no reference.

## Directions, in order

1. Bugs, three tasks open at most, each on a part of the library of its own.
2. Cases, each on a part of its own.

## Never a task

- A change of `lib/`, `driver/`, `bee/`, `hive/` or `.github/`. A fix is the architect's.

## An accepted bug

It is public. The architect fixes it on the hive's branch and moves its input to `cases/` with the answer the library
then gives, before another task asks for a bug in the same part.

## The private check, before each publication

The architect reads the accepted file as a stranger's work, then replays it with `sh bee/check.sh` in the sandbox, in
a container with no network. A case that does not answer as it says, or a bug file that shows nothing, is not
published.
