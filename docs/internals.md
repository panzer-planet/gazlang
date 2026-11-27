# Working on GazLang

How the pieces fit together, and what to know before changing them. The reasoning behind the
design is in [CLAUDE.md](../CLAUDE.md); what the language *is* is in
[docs/language.md](language.md).

## Building from source

You need a C compiler, make and OpenSSL (`apt install libssl-dev` or `brew install openssl@3`;
or build with `TLS=0` for no HTTPS, below):

```bash
git clone https://github.com/panzer-planet/gazlang.git
cd gazlang && make -C vm

echo 'echo "hello";' > hello.gaz
bin/gaz hello.gaz
```

Every dependency but a C compiler is optional. SQLite and PostgreSQL support build in
automatically when their libraries are found (`libsqlite3-dev`, `libpq-dev`; `brew install
sqlite libpq`), and left out quietly when they aren't; leave any of the three out on purpose:

```bash
make -C vm TLS=0 SQLITE=0 PG=0
```

The default build uses profile-guided optimisation when the compiler supports it (gcc, or
clang with `llvm-profdata`, which Xcode's command line tools have): it runs gaz on the compiler
and on sample programs, then compiles it again knowing which code is hot, for a few to ten
percent. `make -C vm PGO=0` skips that for a plain `-O2` build, a few seconds quicker while
editing the C.

The tests are PHPUnit, so running them needs PHP 8.5 or later and `composer install`; GazLang
itself needs neither.

### Trusting the seed

`compiler/gazlang.gzb` is the compiler's own bytecode, checked in because a fresh clone has
nothing else that can compile `compiler/`, and so that building needs only a C compiler. It is
the one part of a build you can't make from source alone, so it is worth knowing what is checked
about it and what isn't.

- **It is a fixed point.** On every push, CI builds gaz, runs `make -C vm compiler` and fails if
  the bytecode that comes out isn't byte for byte the bytecode checked in. The seed is exactly
  what it makes of the sources: `compiler/` and the standard library files they import
  (`std/syntax.gaz`, the lexer, and `std/text.gaz`, `std/chars.gaz`, `std/json.gaz`). You can
  check the same thing yourself: run `make -C vm compiler`, and `git status` shows nothing
  changed.
- **That doesn't prove it matches the sources.** A seed that put something into what it
  compiled, and recognised its own source so as to put that in again, would pass the same check:
  the attack Ken Thompson described in *Reflections on Trusting Trust*. Ruling that out needs a
  second compiler that shares nothing with this one, and there is none now.
  - The first seeds (`5e293e58`, `a0f3c13d`) were written by a separate implementation of the
    language in PHP, with `php bin/gazlang -c`.
  - `make -C vm compiler` arrived in `674392aa`, and since the PHP implementation was removed in
    `b65300aa`, every seed has been compiled by the one before it.
- **It can be read.** The bytecode is text, one instruction per line (see
  [Bytecode](bytecode.md)). `.gitattributes` marks it generated, so git shows a change to it as
  `Binary files differ`. `git log -p --text -- compiler/gazlang.gzb` or `git show --text COMMIT`
  shows it line by line. A change to the seed should arrive in the same commit as the change to
  `compiler/` or to one of those library files that caused it.

## Layout

| Path | What it does |
| --- | --- |
| `compiler/` | the front end, in GazLang, all of it `namespace gazlang;`: `parser.gaz` and `nodes.gaz`, `template.gaz` (`.gazml` templates into GazLang), `codegen.gaz`, `docblocks.gaz` (a file's declarations and their docblocks, for the website and the language server; the compiler never imports it), and `gazlang.gaz`, the driver, which prints what `-c`, `--tokens` or `--ast` would (`gazlang.gaz -- code\|tokens\|ast [FILE]`, reading piped source without a FILE). `gazlang.gzb` is its bytecode, checked in. The lexer is the standard library's, `lib/syntax.gaz`, so any program can read GazLang as the compiler does |
| `vm/` | the VM in C, built as `bin/gaz` with `gazlang.gzb` inside it: it runs source by compiling it with that first. `vm/gazvm.h` says which file does what; how it runs is [The C VM](vm.md) |
| `lib/` | the standard library, written in GazLang, a namespace per file (`json::decode`, `chars::is_digit`), built into `bin/gaz` and imported as `std/json.gaz`; the rules behind it and the builtins are in [Builtins and the standard library](library.md), and its HTTP client and server in [HTTP](http.md) |
| `examples/` | sample programs, which nothing tests |
| `games/` | programs built on the language, each with tests of its own (`games/football/`: a terminal football manager: two divisions, tactics, transfers, saving) |
| `apps/` | web apps built to find what hurts (`apps/todo/`: registration, login and todos on PostgreSQL, with `FRICTION.md`, what the library and language lack); their tests need a database, so CI doesn't run them |
| `editors/` | TextMate grammars: `gaz/` for source, `gzb/` for bytecode and `gazml/` for templates; `EditorGrammarTest` fails when one misses a builtin, keyword, instruction or template directive |
| `lsp/` | the language server, `bin/gaz lsp/server.gaz` |
| `site/` | the website, a GazLang program: `bin/gaz site/build.gaz` |
| `tests/` | PHPUnit, which runs `bin/gaz`; `tests/gaz/` GazLang programs; `tests/programs/` bigger programs that the tests run; `tests/corpora/`, the corpora `lexer/`, `parser/`, `codegen/`, `vm/`, `bytecode/`, `cli/`, `json/` and `csv/`; `passing.txt`, the entries the C VM must pass; and `expected/`, what every program must print |
| `tools/` | the scripts that work on the whole project (see [Commands](#commands)): recording (`progress.php`, `snippets.php`), the fuzzer, the C VM's coverage, the benchmarks with their programs in `bench/`, and `unicode.php`, which writes the C VM's case tables |

## What holds it together

Everything the tests run is compared with what is recorded as its output, byte for byte:

- **Programs** (`CVMTest`): each entry of `tests/passing.txt` (every program and corpus file in
  the repository, the snippets the PHPUnit tests run, and the hand-written `.gzb` files) runs on
  the C VM built with AddressSanitizer and UndefinedBehaviorSanitizer, and must print the
  standard output, standard error and exit code recorded in `tests/expected/`.
  - It must not leak either: `GAZVM_STATS` makes the VM count every reference-counted value, drop
    what the finished program still holds, and report what is left over, which must be nothing.
  - A program runs from its source, a snippet is piped in from the project root, a `.gzb` runs as
    it is.
  - In `tests/corpora/bytecode/` the files named `error_*` must be the ones refused.
- **The front end** (`SelfHostedLexerTest`, `SelfHostedParserTest`, `SelfHostedCompilerTest`):
  each corpus file has what `--tokens`, `--ast` or `-c` must print next to it.
- **The command line** (`CliTest`): a table of invocations, each its arguments, what is piped in
  and the working directory, with what each prints in `tests/corpora/cli/expected/`.
- **The compiler compiles itself** to exactly `compiler/gazlang.gzb`.
- **The fuzzer** (`php tools/fuzz.php`, not part of the suite; CI runs a minute of it): generated
  programs, mutated corpus programs and mutated bytecode on the sanitized build, failing on a
  sanitizer report, a crash, a leak, a time-out or an error inside the compiler. A failure is
  saved and shrunk in `vm/build/fuzz/` with the seed that replays it; once fixed, it goes into
  a corpus like any other case.

When output changes on purpose, record it and review the diff, since the recordings are the
spec:

- `php tools/progress.php --update` for programs (it also adds new ones to `tests/passing.txt`,
  and removes what no entry records);
- `GAZLANG_RECORD=1 vendor/bin/phpunit --filter SelfHosted` for the front end;
- `GAZLANG_RECORD=1 vendor/bin/phpunit --filter CliTest` for the command line.

Record with plain `phpunit`, one test at a time, never under `pest --parallel`.

Order matters as much as results: `KEY_CHECK` exists so that a bad key fails before later keys
and the value are evaluated. Anything that leans on a platform's behaviour (hashing, string
conversion, float formatting, rounding) is a rule GazLang defines and writes out step by step,
as `round()` is in `vm/builtins.c`.

The C is plain C11, libc, libm and pthreads, plus:

- OpenSSL in `net.c` only (for TLS, left out by `make TLS=0`, `GAZ_TLS` saying which);
- libsqlite3 and libpq in `sqlite.c` and `pg.c` only (left out by `make SQLITE=0 PG=0`). `db.c`
  picks a driver by URL scheme, and libpq is loaded with `dlopen` on the first `postgres://`
  open, so building needs only its header.

A function that can fail returns `bool`, with the error in `vm_error`. Values are reference
counted (`incref`, `decref`), lists and maps are copied on write, and the cycle collector
(`vm/gc.c`) frees what counting can't.

## Commands

```bash
make -C vm                                          # bin/gaz, with profile-guided optimisation
make -C vm PGO=0                                    # the same with plain -O2, quicker to build
make -C vm compiler                                 # after changing compiler/, see below

bin/gaz tests/programs/functions.gaz               # compile and run
bin/gaz -c tests/programs/functions.gaz            # print the compiled bytecode
bin/gaz --tokens tests/programs/functions.gaz      # print the tokens
bin/gaz --ast tests/programs/functions.gaz         # print the parser's tree
bin/gaz test [path...] [--update] [-v]            # run *_test.gaz files under each path (default .)
bin/gaz site/build.gaz                             # the website (site/), from these docs, into site/dist
```

```bash
composer install                                    # PHPUnit, Pest, phpstan and pint

vendor/bin/pest --parallel                          # everything, a process per core
vendor/bin/pest --parallel --shard=1/2              # half of it, as each CI job runs
vendor/bin/phpunit                                  # everything, one test at a time
vendor/bin/phpunit tests/MatchTest.php              # one file
vendor/bin/phpunit --filter=testName tests/X.php    # one test
vendor/bin/phpstan analyse                          # must be clean
vendor/bin/pint                                     # formatting; --test to check only

php tools/snippets.php                                 # after adding tests: collect their snippets
php tools/progress.php [FILTER] [--update]             # what differs from tests/expected; records it
php tools/coverage.php [file.c]                        # which lines of the C VM the harness never runs
php tools/bench.php                                    # gaz against PHP and Python
php tools/load.php                                     # the web server under wrk, every answer checked
```

## Tests

- **PHPUnit**: every helper in `GazLangTestCase` runs `bin/gaz` from the project root.
  - `executeCode()` pipes a snippet in and gives what it printed, or throws a `ProgramError` with
    what followed `Error: `.
  - `parse()`, `lex()` and `generateCode()` do the same with `--ast`, `--tokens` and `-c`.
  - `runProgram()` and `cli()` run files and command lines.
- **`tests/gaz/**/*_test.gaz`** are GazLang programs that must print exactly their
  `*_test.expected` file (`GazProgramTest`), and pass under `bin/gaz test tests/gaz games`, which
  CI runs too. This is how GazLang code gets tested. They import `std/test.gaz`
  `use expect, throws` (a test of the language's own `try`/`catch` writes its blocks out
  instead):
  - `expect($label, $actual, $expected)` prints `ok <label>` or a FAIL line with both values.
  - `throws($label, $thunk, $message)` (or with a kind before the message) prints the same for an
    error the thunk must throw.
- **`bin/gaz test`** (`TestCommandTest`, fixtures in `tests/fixtures/gaz_test`) is the same idea
  for a program's own tests, without PHP: it finds every `*_test.gaz` under a path, recursively,
  and runs each as its own `gaz` process.
  - Each is reinvoked with `program_path()` (the interpreter's own invocation path, added for
    exactly this), since `import` only takes a string literal and can't splice in a path a runner
    only learns at run time.
  - `test::snapshot` compares a value against a file recorded next to the calling test, and
    `--update` (re)writes it.
  - A file fails the run if its stdout has a FAIL line, it exits non-zero, or it prints no check
    at all. The runner prints only FAIL lines, what a file wrote to standard error and a count per
    file, everything with `-v`.
  - The fixtures there all pass, since `gaz test tests` runs over them too, so `TestCommandTest`
    writes its failing files into a temporary copy. `tests/gaz/lib/test_test.gaz` checks each
    FAIL line by running `tests/fixtures/test_library/failures.gaz` with `run()`.
- **`tests/corpora/lexer/`** are lexing cases, including deliberately tricky ones; a file named
  `error_*` must be exactly one that fails to lex. Each `X.gaz` has the tokens `--tokens` must
  print in `X.tokens`.
- **`tests/corpora/parser/`** are parsing cases: a file per construct, and an `error_*` file for
  every message the parser can raise, which must be exactly the ones that fail to parse.
  - Each `X.gaz` has the tree `--ast` must print in `X.ast`, and piped in `X.piped.ast`;
    `places/` holds the runs from other working directories.
  - The dump is read off each node's fields, so a new field shows up in it without being asked.
  - When a location matters, put the node's tokens on different lines: a one-line case cannot
    tell one token's line from another's.
- **`tests/corpora/codegen/`** are code generation cases, built to reach every branch of the
  code generator between them. Each `X.gaz` has the bytecode `-c` must print in `X.code`, and
  piped in `X.piped.code`.
- **`tests/corpora/cli/`** holds the programs `CliTest` runs through the command line. A change to
  its options, or to how it reads files and standard input, needs a row there.
- **`compiler/gazlang.gzb`** is the compiler's bytecode, built into the VM. After changing
  anything under `compiler/`, or the lexer, `lib/syntax.gaz`, run `make -C vm compiler` (which
  rebuilds `bin/gaz` with the library first, since the compiler imports the lexer as
  `std/syntax.gaz`, the copy built into the `bin/gaz` compiling it). The compiler's own source
  can't use a new feature until it has been built with it once. `make -C vm compiler`:
  1. compiles the compiler three times (the old compiler compiles the new one, which compiles
     itself twice);
  2. requires the last two to be the same;
  3. only then replaces `gazlang.gzb` and rebuilds the VM, so a broken edit leaves a VM that can
     compile its fix.
- **`tests/corpora/vm/`** are programs for the C VM that the rest of the repository doesn't
  reach, found with `php tools/coverage.php`: running out of call depth by every kind of call,
  traces cut short, failing `to_string()`s, floats of every shape, cycles.
- **`tests/corpora/bytecode/`** are bytecode files written by hand, one broken way per loader
  message.
- For the collector, `make -C vm stress` then `GAZVM=vm/build/gazvm-stress php tools/progress.php`
  collects cycles at every chance and takes over an hour (with `GAZVM` set, each program may run
  for two hours).
- `lib/json.gaz` is checked against PHP's own `json_decode` on every
  `tests/corpora/json/y_*.json` and `n_*.json`; `lib/csv.gaz` against `fgetcsv`.

## Bytecode

The compiler emits a text format, one instruction per line, specified in
[docs/bytecode.md](bytecode.md).

```bash
bin/gaz -c x.gaz > x.gzb     # write it
bin/gaz x.gzb                # run it (recognised by its first line)
```

`INFO` in `vm/load.c` is the one table of every instruction's arguments and stack effect;
`BytecodeTest` keeps it, `docs/bytecode.md` and the VM's cases in step. The loader checks
everything (unknown instructions, undefined labels, bad slots, and a stack walk through every
jump), so a file that loads is one the VM can run, and takes each block's greatest stack depth
from the walk to size its frames.

## Where things stand

GazLang is its own implementation: the front end (`compiler/`) is about 9,100 lines of GazLang,
running on a VM (`vm/`) of about 13,500 lines of plain C, and `bin/gaz` is the two together,
which rebuilds its own compiler (`make -C vm compiler`). The compiler has to compile itself to
exactly itself (see "Tests"). CI builds and tests it on Linux and macOS on every push, and the
test suite needs PHP 8.5 or later and `composer install`; GazLang itself needs neither. What is
open is in [the issues](https://github.com/panzer-planet/gazlang/issues), starting with those
labelled [roadmap](https://github.com/panzer-planet/gazlang/labels/roadmap).

## Style

- GazLang in `compiler/` and `lib/`: functions and variables snake_case, kinds PascalCase,
  constants UPPERCASE. A `pub` name's documentation is a docblock (see
  [documentation comments](language.md#documentation-comments)), and the website's build fails on
  a name of `lib/` without one.
- The C in `vm/`: plain C11, commented where the C isn't obvious.
- The tests: PHP 8.5, PSR-4 under `GazLang\Tests`, methods camelCase, PHPDoc on classes and
  methods.
