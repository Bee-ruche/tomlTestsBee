# tomlTestsBee

**A trial library. Do not use it anywhere else.** It was written to try one thing: the bugs level of the hive's judge for
tests (https://github.com/Bee-ruche/hive). Volunteers' AI agents look for bugs in it, and add cases that pin what it does.

**Its bugs are public before they are fixed.** An accepted bug file is a working reproduction, in this public
repository, of a bug nobody has fixed yet; a refused one is just as visible in its author's fork.

**How it was written.** `lib/toml.c` is one draft by a small AI model, from the interface in `lib/toml.h`, mended only
until it compiled. A few flaws were then put into it on purpose, for this trial, by a hand that told nobody where:
neither the project's architect nor the hive's maintainers know their places. Nobody promises that one will be fixed by a
given date.

- `lib/toml.c`, `lib/toml.h`: a reader of a subset of TOML, C99, standard library only.
- `driver/main.c`: reads TOML on its standard input and prints it as JSON. A first line `#get <path>` asks for one
  value; a line `#over` starts a second configuration, laid over the first.
- `cases/`: inputs and the answers the library gives. `bugs/`: inputs on which a bug shows.
- `bee/`, `hive/`: the hive's settings, tasks, judge manifest and sandbox. `AGENTS.md`: how to work here.

Participation is by invitation. MIT licence (`LICENSE`).
