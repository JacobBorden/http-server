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

Use three fresh build directories per configuration on Linux with GCC, GNU ld and CMake 3.20 or newer. Repeat with `Release`.

```sh
mkdir -p build
for mode in legacy loopback; do
  dir="build/Debug-$mode"
  cmake -S . -B "$dir" -G Ninja -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Debug \
    -DHTTP_SERVER_TRANSPORT_TEST="$mode" &&
  cmake --build "$dir" --parallel 2 &&
  ctest --test-dir "$dir" --output-on-failure --no-tests=error || exit 1
done
bash tests/check-installed-loopback.sh Debug build/Debug-installed
```

All three modes require Git pin verification. An empty setting (the default) keeps the original dependency and skips the socket fixture. The `loopback` setting selects the candidate checkout for that build only. Only the test executable calls its new TCP API. The server executable still uses the legacy API.

The script fetches NetworkingLibrary `e914b613019f4df9f08094540a6a35a4187b60b3` by commit, verifies HEAD and installs its loopback package in a new directory. It moves the install to a path containing a space and moves the original producer tree away. The `installed` build finds `NetworkingLibrary::loopback` only under that prefix and links it to the same fixture. The HTTP server still builds against `928837c`. The package exports no revision metadata, so use the script for reproducible pin evidence. To repeat the previous installed comparison, rebuild with the script pin set to `cc3f0b892ae424079bd38e5bd635ea9c33cf4eb7` in a fresh directory.

Each restart test sends a three-byte POST body (`61 00 ff`) to an ephemeral IPv4 loopback port. It passes the received byte count to the HTTP parser, checks the complete echo in memory and compares the wire bytes through EOF. The peer either half-closes immediately after sending or keeps its write side open until it reads EOF from the server. After closing the connection and listener, each test checks immediate reuse of the same port. CTest gives each close order its own 15-second timeout.

| Linux transport | Peer closes first | Server closes first |
| --- | --- | --- |
| `legacy` at `928837c` | Both exchanges deliver only `61` despite a declared length of three. | Only `61` arrives. A direct bind on the same address must fail with `EADDRINUSE`. |
| `loopback` at `e11d6c4` | Both exchanges deliver all three bytes. | Both exchanges deliver all three bytes. |
| `installed` from `e914b61` | Both exchanges deliver all three bytes. | Both exchanges deliver all three bytes. |

The legacy checks characterize known failures. After a server-first close the test verifies that the legacy connection and listener descriptors are closed, then uses the same bind settings directly because the legacy constructor retries and can exit. This check establishes no recovery time. The candidate uses its own listener for both exchanges.

The source and installed candidates also receive a POST containing bytes `00` through `ff` in order. The fixture reads three fragments under one deadline, splitting the final header CRLF and pausing after the first body byte (NUL). It checks the entire request before parsing. Legacy line folding removes LF from this body, so the exact response through EOF must declare and contain 255 bytes. Raw body preservation remains separate in #136.

For the source and installed candidates, the single-threaded fixture observes Linux `bind`, `connect`, `listen`, `accept4` and `close` with GNU ld wrappers. Before the first POST in each restart test, a second listener attempts to bind the occupied port. It must report `EADDRINUSE`, return a closed owner with port zero and close its descriptor exactly once before returning. Destruction must leave the close count unchanged. The original listener must still serve the POST and restart on the same port.

The accept retry test queues a binary POST and half-closes the peer. The fixture injects `EMFILE` once before the real `accept4`. The caller must receive that error with a closed socket owner while the listener stays open on the same port. On the caller's retry, the fixture injects `EINTR` once. The library must retry internally under the original deadline, accept the queued connection and deliver the complete request. The peer checks the exact echo through EOF. This simulates both errors without exhausting process descriptors.

The client retry test binds a native loopback socket without listening. Both candidates must report `ECONNREFUSED` and return a closed client owner. The fixture verifies one native close before return and checks the count again after destruction. The same socket then starts listening on the reserved port. A fresh client must send the binary POST and receive the exact HTTP echo through EOF. The client operations share a three-second deadline. CTest bounds the entire test, including native server operations, to 15 seconds.

The restart tests check that the accepted socket and listener are closed immediately, then repeat both close calls. Each descriptor must receive exactly one native close call through owner destruction.

The reset test sends a POST or response declaring four body bytes with only `61 00 ff` present. After the receiver reads the header, the sender closes with zero-time `SO_LINGER`. The queued body read must return three bytes and `ECONNRESET`, leaving the fourth byte untouched. The receiver retains its socket and a send must report zero bytes with `EPIPE`. The fixture counts one close per descriptor through destruction. This serial test covers an already queued reset in both directions and stops before parsing.

The partial-send test uses a POST with a 1 MiB binary body and its generated response. In each direction the fixture limits the socket buffers and counts positive Linux `send` results. At the first `EAGAIN` the peer reads and checks a 257-byte prefix including NUL and `ff`, then closes with zero-time `SO_LINGER`. The wrapper restores `EAGAIN` so the sender handles the real reset. `send_all` must return `ECONNRESET` and exactly the count accepted locally, greater than the verified prefix and less than the full message. The sender keeps its socket and a retry returns zero bytes with `EPIPE`. Each descriptor closes once. This serial test makes no claim about delivery beyond the prefix.

The half-close test sends a 1,024-byte binary POST body and shuts down only the client's write side. The server reads through EOF, then parses the received bytes and returns the complete echo over the same connection. The server also shuts down its write side. In each direction the first read must report the exact message length with EOF, a second read must report zero bytes with EOF and neither may overwrite the guard byte. A further write must return zero bytes with `EPIPE`. Both sockets stay open until destruction. The fixture checks one close per descriptor and shares a three-second deadline across the exchange.

The cancellation test splits a six-byte binary body after `61 00 ff` in both a POST and its HTTP echo. After an idle `ppoll`, the fixture sends `62 00 fe` and requests stop on the next real readable wake, before the library retries the read. `receive_exact` must report cancellation with the headers and first three bytes intact and the rest untouched. A retry on the same socket must recover the suffix exactly once, followed by EOF. The test checks one close per descriptor. It runs serially under one three-second deadline and does not measure cross-thread wake latency.

An incomplete POST declares three body bytes and sends only two (61 00) before the peer half-closes. Both loopback candidates must report EOF with the exact partial count, preserve all received bytes and leave the missing byte untouched. The socket and listener stay open until scope exit. Their destructors must close both descriptors exactly once. The peer must see EOF without a response. This test stops before parsing.

This fixture bypasses the production connection handler and uses a known request size. Cross-thread cancellation, general HTTP framing, cleanup on other failure paths and production migration require separate validation.

## Scheduled maintenance

A Codex weekday maintenance automation checks current master and open PRs, prioritizes a failing check or a tested canonical PR, and handles at most one bounded repair per run. Existing unreleased work and clean user checkouts must be preserved. New work is committed and pushed on an isolated branch with a draft PR; existing PR repairs are revalidated on their new head. Review and merge remain separate decisions. Never bulk-close equivalent-looking PRs or deploy/release automatically.

Record the checked SHA, command results and nonzero test counts in automation memory. Track the selected canonical PR and already-reported blockers to avoid repeated work. Alerts go only to private #codex-ops (C0C01JWQ77Y) for a meaningful change, failure, recovery, or required user action. Record delivery only after Slack confirms it; keep unchanged runs quiet.
