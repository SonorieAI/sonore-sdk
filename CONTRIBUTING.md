# Contributing

Thanks for looking. This file is short on ceremony and specific about the two
things this repository is strict on: **every claim is measured**, and **every
public type is accounted for**.

## Before you start

- **Open an issue first for anything large.** A new DSP class or a new plugin
  format is a conversation, not a surprise pull request.
- **Small fixes need no ceremony.** A wrong constant, a missing `<cstddef>`, a
  comment that lies: just send it.

## The two hard rules

### 1. A claim in a header must be measured in the tests

`sdk/tests/sdk_tests.cpp` is one file, and it is the specification. If your
header says a filter is −3 dB at its cutoff, a test asserts −3.01 dB at that
cutoff. If it says the latency is 24 samples, a test reads 24 back.

"It sounds right" is not a measurement, and neither is agreeing with your own
reference implementation: the K-weighting meter in this project agreed with
its own port perfectly and was 0.26 LU away from the published ITU table. Grade
against the standard, the paper, or the analytic result.

Emulations carry a further rule: cite the paper you implemented in the header,
and implement *that*, not a curve fitted to look like it. Where a model is
structural rather than component-level, the header must say so plainly (see
`passive_eq.h` for the tone).

### 2. Every public type needs a feature-map row

`scripts/feature-map.mjs` names every public class and what it is for;
`npm run verify:unclaimed` fails if a public type has no row. This is not
paperwork: it is what stops the library from growing capabilities nobody can
discover.

## Where things are

```
sdk/        the framework: headers, CMake helpers, docs, examples, tests, third-party headers
scripts/    the checks below, and the generators of llms.txt, the skill and the API reference
skills/     the skill for coding agents, generated
.github/    CI, on every platform
```

Run every command from the root of the repository.

## The gate

```
npm run verify:sdk
```

Configures, builds the examples, runs the DSP measurements, drives the built
binaries as a real host, runs the industry validators when they are present,
and compiles the whole thing to WebAssembly. On Windows it also cross-builds
and runs the suite under WSL, because building on one OS hides real bugs: MSVC
leaks `<cstddef>` through other headers where gcc does not, and a Windows-only
run once let a platform guard return `"win32"` on Linux.

Faster loops while you work:

```
npm run verify:features     # the feature map still matches the headers
npm run verify:unclaimed    # no public type is undocumented
npm run verify:headers      # header hygiene (windows.h, include rules)
npm run verify:namespaces   # no duplicate free functions across headers
npm run verify:rt           # real-time-safety rules on audio-thread entry points
npm run verify:parity       # every audited reference class carries a decision
npm run verify:llms         # llms.txt, llms-full.txt and the skill match the headers
npm run verify:mcp          # the MCP server finds every public type, and answers as MCP says
```

`npm run llms` writes the files `verify:llms` checks: run it after changing a header, a guide or
the README of a generated project.

The industry validators, `clap-validator` and `pluginval`, are downloads that are not committed.
On Windows, put `clap-validator.exe` and `pluginval.exe` into `sdk/tools/` and `verify:sdk` uses
them; without them it says that it skips those steps. CI fetches both for its Linux and Windows jobs.

And the slow one, for a change that touches a wrapper, a parser, or anything
two threads share:

```
npm run verify:sanitize     # every wrapper, the suites and the parser fuzzer under
                            # ASan+UBSan; the sampler handover under TSan (~1 h)
```

It runs under gcc -- natively on Linux, through WSL on Windows -- and CI runs
it on every push as its own job. `verify:sdk` already runs the quick passes
of the same fuzzer, the sampler stress and the two-thread plugin probe
through ctest; the sanitizers are what turn "did not crash" into "did not
misbehave". Anything that crosses from the main thread to the audio thread
goes through an atomic (`SharedParam`, `SharedFlag`) or the UI queue, and
the TSan leg fails on anything that does not.

Three more rules the new legs enforce. An event is only as big as its header
says: cast a CLAP event through `eventAs<T>()`, never a bare
`reinterpret_cast`, or a short header reads past the host's storage. Every
process() shape the native wrappers accept must also dispatch in
`wasm_abi.h`, and the wasm test compiles every example to prove it. And
anything that changes a process path, state, parameters, presets or latency
is worth a `verify:reaper` run: it is the one check with a host we did not
write on both ends -- REAPER renders, automates, saves and reopens the
examples, and its renders must equal our own host's.

MSVC accepts code that gcc and clang refuse. On Windows, `verify:clang` runs
clang's front end (Visual Studio's own clang-tidy, no clang install needed)
over every translation unit and fails on any error or any warning in a public
header; `verify:sdk` runs it when clang-cl is not installed. Its first run found
a nested `Options` default argument that would have broken every Linux and
macOS build.

A pull request goes to `develop`, where work lands; `main` is the newest release and changes only
with one. It is expected to be green on `verify:sdk`. If a leg of it cannot
run on your machine (no WSL, no emscripten, no validators), say so in the PR:
those legs skip loudly rather than pretending to pass, and CI runs all three
platforms anyway.

## Changing the public API

The SDK follows Semantic Versioning (sdk/README.md, "Versions and compatibility"). Adding is a
minor version. Removing or changing something a caller uses is not done in a 1.x release: mark it
`SONORE_DEPRECATED("<version>: use <replacement>")`, keep it working, list it in the CHANGELOG,
and remove it in the next major, no sooner than one minor release later. A change to what a plugin
sounds like or how a saved session restores goes under "Changes that can affect an existing
plugin" in the CHANGELOG, and saved state from any 1.x build must keep loading.

Every change a user of the SDK can notice adds a line under "Unreleased" in `sdk/CHANGELOG.md`, in
the same pull request.

## Making a release

`develop` is where work lands, and its version ends in `-dev`. `main` is the newest release and
nothing else, so whoever downloads the repository gets one. A release is a tag, `v1.2.3`, and is
never moved: a mistake in one is fixed by the next. `scripts/release.mjs` writes the version in
every place that has it, so nobody edits those by hand. Two of them are the agent plugins
(`.claude-plugin/`, `.codex-plugin/`): they are installed from `main`, and move when it does.

1. **The changelog.** Read "Unreleased" as a user would. A minor or a major needs a `### Highlights`
   at its top, which becomes the release page.
2. **A candidate**, for a minor or a major: `npm run release:set -- 1.2.0-rc.1`, a pull request, then
   on `develop` `git tag -s v1.2.0-rc.1` and push the tag. Afterwards `npm run release:set -- 1.2.0-dev`.
   Load the plugins CI built into real DAWs, and repeat with `rc.2` until nothing is found.
3. **The release**: `npm run release:set -- 1.2.0`, which closes "Unreleased" under the number and
   today's date, in a pull request to `develop`. Then a pull request from `develop` to `main`,
   merged with a merge commit and not squashed, and the tag, `v1.2.0`, on `main`.
4. `.github/workflows/release.yml` runs on the tag. It refuses one that does not match the version
   or is not on `main` or a `release/` branch (a candidate may be on `develop`), runs the whole of CI on it, and drafts the GitHub
   release: the notes, the source and the API reference of that version, and their checksums.
5. **Read the draft and publish it.** Nothing is public until somebody does.
6. **The docs site** gets the version: `npm run sdk -- <checkout of the tag>` in its repository. The
   version before it stays at its own address.
7. **Reopen `develop`**: `npm run release:set -- 1.3.0-dev`, before anything else is merged.

A fix for a release goes on `develop` first, then onto `release/1.2`, a branch made from the
`v1.2.0` tag when it is first needed, where it becomes 1.2.1. While 1.2 is the newest release,
`release/1.2` is merged into `main` and tagged there; an older one is tagged on its own branch.
Its changelog section is then copied to `develop`.

## House style

- **C++17, header-only, no dependencies.** No new third-party code without a
  conversation: the SDK exists partly to not have a framework runtime.
- **No allocation, no locks, no I/O on the audio thread.** Fixed-size storage,
  `flushDenormal` where a filter can decay to zero, and everything sized at
  `prepare()` time. `verify:rt` checks the entry points; the rest is on you.
- **Big objects are members, never locals.** The wasm stack is 64 KB and a
  reverb is hundreds of kilobytes.
- **Comments explain *why*, and record what bit you.** The headers in this
  repository read like a lab notebook on purpose: when a measurement corrected
  an assumption, the correction is written down where the next person will
  look. That is the most valuable thing in the codebase. Please add to it.
- **Report latency.** Anything that delays its signal declares
  `latencySamples()`, or every parallel mix it sits in is silently smeared.

## Certificate of origin (DCO)

This project uses the [Developer Certificate of Origin](https://developercertificate.org/)
rather than a CLA. Sign off your commits:

```
git commit -s -m "your message"
```

which appends `Signed-off-by: Your Name <your@email>`. That line means you
wrote the patch, or otherwise have the right to submit it under Apache-2.0.

Contributions are accepted under Apache-2.0, the same licence as the project,
per section 5 of the License. Please do not paste code from another framework:
this SDK's DSP is written from published mathematics precisely so that its
provenance is clean, and a single adapted function would compromise that for
everybody.

## Security

Do not open a public issue for a vulnerability. See `SECURITY.md`.
