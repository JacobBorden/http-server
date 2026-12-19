# Development and maintenance workflow

Start from current origin/master in an isolated branch or worktree. Preserve unrelated local changes. Search existing PRs and issues before opening a new one; compare actual diffs and test evidence, not titles. Extend an existing suitable PR when possible. Keep each change bounded and reviewable.

## Validation

```sh
cmake -S . -B build -G Ninja -DBUILD_TESTING=ON -DHTTP_SERVER_VERIFY_NETWORKING_PIN=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build --parallel 2
ctest --test-dir build --output-on-failure --no-tests=error
```

Repeat in a separate Release build directory. CMake fetches external dependencies when needed; no manual dependency checkout is required. GitHub CMake checks run for master pushes, PRs, and manual dispatch. A zero-test run is a failure. Do not run demo executables against public services as a build check.

Fresh CMake fetches pinned Google Test and NetworkingLibrary revisions into the build tree. With the verification option enabled, configure prints the NetworkingLibrary Git HEAD and fails if it cannot read the revision or the revision differs from the pin. Use a fresh build directory without source overrides to reproduce CI. The check compares commits only. It does not inspect local modifications or test transport behavior. The option defaults to OFF so local builds can still use source archives.

CTest covers request parsing, response generation, traversal protection, and binary response length. Response bodies now use the exact file length, preserving embedded null bytes and avoiding reads beyond the allocated buffer.

## Linux transport comparison

Use two fresh build directories per configuration on Linux with GCC, GNU ld and CMake 3.20 or newer. Repeat with `Release`.

```sh
for mode in legacy loopback; do
  dir="build/Debug-$mode"
  cmake -S . -B "$dir" -G Ninja -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Debug \
    -DHTTP_SERVER_TRANSPORT_TEST="$mode" &&
  cmake --build "$dir" --parallel 2 &&
  ctest --test-dir "$dir" --output-on-failure --no-tests=error || exit 1
done
```

Both modes require Git pin verification. An empty setting (the default) keeps the original dependency and skips the socket fixture. The `loopback` setting selects the candidate checkout for that build only. Only the test executable calls its new TCP API. The server executable still uses the legacy API.

The test sends a three-byte POST body (`61 00 ff`) to an ephemeral IPv4 loopback port. It passes the received byte count to the HTTP parser, checks the complete echo in memory and compares the wire bytes through EOF. The peer half-closes first. The listener stops and the test repeats on the same port under one 15-second CTest timeout.

- `legacy` at `928837c` must reproduce the known short send. Only `61` arrives despite a declared length of three. A passing characterization records this incompatibility.
- `loopback` at `32535d7` must deliver all three bytes both times.

This fixture bypasses the production connection handler and uses a known request size. Server-first close, cancellation of blocked operations, general HTTP framing and production migration require separate validation.

## Scheduled maintenance

A Codex weekday maintenance automation checks current master and open PRs, prioritizes a failing check or a tested canonical PR, and handles at most one bounded repair per run. Existing unreleased work and clean user checkouts must be preserved. New work is committed and pushed on an isolated branch with a draft PR; existing PR repairs are revalidated on their new head. Review and merge remain separate decisions. Never bulk-close equivalent-looking PRs or deploy/release automatically.

Record the checked SHA, command results and nonzero test counts in automation memory. Track the selected canonical PR and already-reported blockers to avoid repeated work. Alerts go only to private #codex-ops (C0C01JWQ77Y) for a meaningful change, failure, recovery, or required user action. Record delivery only after Slack confirms it; keep unchanged runs quiet.
