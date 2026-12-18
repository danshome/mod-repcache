# mod_repcache

[![Build and test](https://github.com/danshome/mod_repcache/actions/workflows/build.yml/badge.svg?branch=develop)](https://github.com/danshome/mod_repcache/actions/workflows/build.yml)
[![License](https://img.shields.io/badge/license-Apache--2.0-1a7f37)](LICENSE)

**Shared observation counters and ordered maps for two Apache HTTP Server 2.4 instances.**
Apache runs the connection, synchronization and recovery code inside its
worker processes. No separate cache daemon is required. A local rule engine
such as ModSecurity decides how to use the results.

Start with the [Windows quick start](#windows-quick-start) or
[build from source](#build-and-verify). For an existing pair, see
[runtime diagnostics](docs/operations.md#runtime-diagnostics) and
[link verification](docs/operations.md#check-a-live-link-without-incrementing-a-counter).

```text
       Primary                                         Replica
  ┌─────────────────────┐                     ┌─────────────────────┐
  │ Apache              │                     │ Apache              │
  │ Request rules       │                     │ Request rules       │
  │       ↕             │    Mutual TLS       │       ↕             │
  │ Ordered counters    │◀───────────────────▶│ In-memory mirror    │
  └─────────────────────┘                     └─────────────────────┘
```

The primary orders observations from both nodes. An observation is reported
as replicated only after both nodes have applied it. Following a restart, a
returning node obtains a complete snapshot from the surviving process before
reporting readiness. Counter keys expire after one hour without activity.
An optional [internal rewrite map](docs/maps.md) instead supports atomic,
multi-key state changes and per-record expiration from local configuration.

## Peer encryption

Enrollment, replication and key rotation use the same TLS 1.3 profile on
all platforms. Both peers require TLS_AES_256_GCM_SHA384, ML-KEM-1024 and
ML-DSA-87 certificates and handshake signatures. Sessions require a fresh
handshake. No classical fallback, resumption or early data is allowed.
After pairing, each peer checks the other's SHA-384 public key pin.

**Upgrading from 0.3.0-rc1 requires fresh enrollment on both servers.**
Use new private directories and a coordinated maintenance window. Keep the
old installation separate for rollback. See the [operating guide](docs/operations.md).

## Code signing policy

Current CI archives are **unsigned**. Verify independently pinned digests.
Read the [code signing policy](docs/code-signing.md) for release checks,
privacy and the proposed signing process.

## Windows quick start

Choose a Windows x64 runtime from [Releases](https://github.com/danshome/mod_repcache/releases)
or the **runtime-win64** artifact from a successful build. Check the archive's
SHA-256 against an independently pinned value before extraction. The release
archive contains the Windows x64 module, library, pairing utility and license
files. Copy the contents of `Release` under Apache's server root, keeping
`bin` and `modules` separate. Use all three binaries from the same archive.

1. Choose a primary, a replica, their explicit unicast IPv4 addresses and a TCP port.
   Allow inbound connections to the primary on that port only from the replica.
   Keep both clocks synchronized within five seconds.
2. Run the first command on the primary and the second on the replica. Replace
   the placeholders and use a new local directory outside the document root.
   For Windows services running as LocalSystem, use elevated consoles.

```text
bin\repcache-pair.exe primary C:\ProgramData\RepCache <primary-ip>:<port> <replica-ip>:<port>
bin\repcache-pair.exe replica C:\ProgramData\RepCache <replica-ip>:<port> <primary-ip>:<port>
```

3. Compare **all six groups** of the verification code on both trusted consoles.
   Type `MATCH` on both only when they agree. Any discrepancy requires a new,
   independently verified pairing. Each machine generates its own key.
   Windows protects it with machine-scoped DPAPI and a restricted directory.
   Operators handle no keys or passwords.
4. Put these directives in the Apache configuration on each host.

```apache
LoadFile "bin/repcache.dll"
LoadModule repcache_module "modules/mod_repcache.so"
RepCachePeer "C:/ProgramData/RepCache"
```

5. Run `bin\repcache-pair.exe --check C:\ProgramData\RepCache` and
   `bin\httpd.exe -t` on both hosts. Start or restart Apache and verify the
   link on both nodes using the [operating guide](docs/operations.md).

Only the primary listens. The replica connects from its selected local
interface using an ephemeral source port. Pairing runs once. Reuse the
enrollment directory on restart or upgrade. A connected pair negotiates
successor keys automatically at the first reconnection after 60 days, with
a daily refresh to handle long-lived connections.

## Apache directives

| Directive | Purpose |
| --- | --- |
| `RepCacheName name` | Use local counters with no peer connection. |
| `RepCachePeer directory` | Select a previously enrolled pair. Choose this or `RepCacheName` for a server. |
| `RepCacheMap file` | After `RepCachePeer`, enable an [ordered map](docs/maps.md) in place of counters. Load `mod_rewrite` first. |
| `RepCacheEvents prefix level-file` | After `RepCachePeer`, enable [daily event files](docs/operations.md#runtime-diagnostics). Change the level file while Apache runs. |

## Integrating a rule

An earlier trusted hook supplies `REPCACHE_KEY`, a 64-character lowercase
hexadecimal digest. Supply the same value on both servers for the observations
to combine. The module handles initial requests with that key, then exposes
the result to later hooks through Apache's request environment. No key means
no increment. Never accept a digest supplied directly by an HTTP client.

| Variable | Meaning |
| --- | --- |
| `REPCACHE_STATUS` | `replicated`, `local`, or `unavailable` |
| `REPCACHE_COUNT` | Total observations for this key. A lookup returns the existing total. |
| `REPCACHE_SOURCES` | Number of contributing **servers** in paired mode, from 0 to 2 |
| `REPCACHE_CONTEXTS` | Distinct contexts in paired mode. 0 means none supplied, 1 means one, 2 means two or more. |
| `REPCACHE_REASON` | Diagnostic category if a paired observation fails |

**An unavailable result has no count.** Handle this condition explicitly.
A timeout can happen after an increment. Requests are never automatically
retried. The module has no default denial policy and has no knowledge of
the identity represented by a digest.

### Distinguish a server change from a change in context

In paired mode the trusted hook can also supply `REPCACHE_CONTEXT`, a
nonzero 64-character lowercase hexadecimal digest. Use a distinct, stable
input for the context and a common group digest for the key. Switching
servers with the same context leaves the context count at 1. A second
distinct context for the same key raises the context count to 2, even
if both observations occurred on one server. The stored context digest
is then discarded. The indicator remains until one hour of inactivity.
Omitted context values never add to the distinct count.

For a later read-only action set `REPCACHE_KEY` and `REPCACHE_LOOKUP=1`.
Omit `REPCACHE_CONTEXT`. This operation reads the ordered state without
adding a record, increasing a count or extending expiry. A confirmed
missing key returns `replicated` and zeroes. Unconfirmed reads return
`unavailable` with no counts. These options require a paired backend.

The [ModSecurity tests](tests/cluster.py) set synthetic values in phase 1
and check the results in phase 2. They allow the same context on either
node, deny the observation introducing a different context and confirm
the decision on the other server with a lookup. Their thresholds are
test fixtures. Choose independent evidence and an outage policy for each
protected route. A change in a client's network can be legitimate.
An observation ordered before the evidence threshold may proceed. Rules
cannot recall a request that was already allowed.

## Operating limits

- Exactly two nodes, one primary, one replica, and up to 65,536 active keys.
  At capacity new keys return unavailable until entries expire.
- Neither node promotes itself during a partition. Both stop reporting
  replicated results while disconnected. Keep an explicit outage policy.
- Restart one node at a time. Losing both in-memory copies resets the counts.
- For local-only counters use `RepCacheName` with a 1–12 character name made
  of letters, digits and underscores in place of `RepCachePeer`. It opens
  no network listener.
- Pair each instance in either counter or ordered map mode. The separate C library provides
  local arbitrary records and an explicit [snapshot API](include/repcache.h).
  Its 512 slots, 32 KiB values and 255-byte context and key limits are
  independent of the paired counter capacity.

## Build and verify

Use CMake 3.20+, a C++17 compiler, Apache 2.4 with APR development files,
and Python 3 for tests. CMake verifies and embeds Lua 5.4.9 in the module.
Set `-DREPCACHE_LUA_ARCHIVE=/absolute/path/lua-5.4.9.tar.gz` for an offline
build. No external interpreter or daemon is used in operation.

| Platform | Build |
| --- | --- |
| Windows x64 | Visual Studio C++ tools, Apache Lounge under `C:\Apache24`, ModSecurity with its runtime dependencies and PowerShell 7. Run `./ci/windows.ps1` in a clean workspace. |
| Debian or Ubuntu | Install apache2-dev, libssl-dev and libapache2-mod-security2. Run `bash ci/unix.sh`. |
| macOS | Install httpd, apr, apr-util and openssl@3 with Homebrew. Run `bash ci/unix.sh`. |

On Unix, run the pairing utility as the Apache worker account. Store its
private directory on a local filesystem with mode 0700. The TLS backend
requires OpenSSL 3.5 or later with ML-KEM and ML-DSA enabled. Windows
uses the OpenSSL runtime supplied with Apache. To build the local library
alone, configure CMake with `-DBUILD_HTTPD=OFF`.

[CI](.github/workflows/build.yml) tests native storage, sequencing and
recovery, the Apache module and the extracted Windows archive. Two Windows
Server Core containers run the package as independent services with
separate key stores and network addresses. They share the runner's kernel.
Validate routing, access permissions and policy on the intended machines
before admitting traffic. See [SECURITY.md](SECURITY.md).

## License

Apache-2.0. See [LICENSE](LICENSE) and [NOTICE](NOTICE).

## Project

- [Change history](CHANGELOG.md) and [release process](RELEASE.md)
- [Troubleshooting and support](SUPPORT.md) and [private security reporting](SECURITY.md)
- [Contributing](CONTRIBUTING.md) and [code of conduct](CODE_OF_CONDUCT.md)
