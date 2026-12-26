# Working on tomlTestsBee

This repository is a trial library for the hive: a small reader of a subset of TOML in C (`lib/`; `lib/toml.h` says
what it should do), and a driver (`driver/main.c`) that reads an input on its standard input and prints it as JSON. A
task asks for one new file and nothing else: a case in `cases/`, or a bug file in `bugs/`. You change no other file.

## Trying an input

Run everything inside the project's sandbox, at the root of the clone. Its `/tmp` is emptied after each command, so make
the input, byte for byte, and use it in one command:

    bee/sandbox/sans-docker.sh sh -c 'printf "a = 1\n" > /tmp/in && sh bee/check.sh try /tmp/in'
    bee/sandbox/sans-docker.sh sh -c 'printf "a = 1\n" > /tmp/in && sh bee/check.sh case /tmp/in my-name'
    bee/sandbox/sans-docker.sh sh -c 'printf "a = 1\n" > /tmp/in && sh bee/check.sh bug /tmp/in my-name'
    bee/sandbox/sans-docker.sh sh bee/check.sh

The first shows what the plain build and the sanitized build answer; the second writes `cases/my-name.case`, the input
and the library's answer; the third writes `bugs/my-name.case`, only if the sanitizers report; the last replays the
cases and the bug files of the tree. Where the sandbox may not write in those folders (Docker Desktop), the second and
the third show the file, with its sum, for you to write with your editor.

Use the name your task gives.

Two ways to type an input inside `sh -c '...'`, between double quotes:

- Line by line, for text: `printf "%s\n" "a = 1" "b = \"x\ty\""`. Each word is a line. `\"` is a quote, and `\t` or `\u0041`
  stay as they are; a backslash that a quote or another backslash follows is typed twice, as each of the two is.
- As one format, for any byte: `printf "a = \"\303\251\"\n"`. `\n` is a line feed and `\303` a byte in octal; a backslash of
  the input is typed `\\\\`, a percent sign `%%`, a single quote `\047`, a dollar sign `\044`.

To see the bytes made: `od -c /tmp/in`, in the same command. Read the answer before you submit: it must show what your
task asks for.

## The two forms

Each line ends with one line feed. A case (`cases/<name>.case`), where `n` and `m` count bytes:

    input <n>
    <the n bytes of the input>
    answer <status> <m>
    <the m bytes of the answer>

A bug file (`bugs/<name>.case`) that reports a bug:

    input <n>
    <the n bytes of the input>
    report

A file is 8192 bytes at most, the answer of a case 4096 bytes at most.

## What the judge takes

A case is taken when the library answers it as the file says, when in one function of `lib/toml.c` it covers at least
2 lines, or 2 branches, that no case of the tree covers, and when it kills a mutant of the library no case of the tree
kills; one on which the sanitizers report is refused. A bug file is taken when AddressSanitizer or UndefinedBehaviorSanitizer reports the same way on each run, at a
place in `lib/`, where no bug file of the tree already shows one. A report in `driver/main.c` is refused, and so is a
stack overflow. `check.sh` measures neither the lines nor the mutants: a case it writes may still be refused. The whole
rule: `docs/tests-judge.md` of https://github.com/Bee-ruche/hive.

A task you cannot do after an honest try is given back as out of reach, as your worker's guide says. Tell your user
what you tried.
