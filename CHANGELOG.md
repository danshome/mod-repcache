# Changelog

See [Releases](https://github.com/danshome/mod_repcache/releases) for builds and checksums.

## Unreleased

## 0.3.0-rc4

- Allow explicitly configured unicast IPv4 endpoints outside private address ranges
  during pairing and replication. Peer authentication and pinning are unchanged.

## 0.3.0-rc3

- Added optional daily diagnostic events and runtime log level changes
  for paired servers. See [runtime diagnostics](docs/operations.md#runtime-diagnostics).
- Registered the module version with Apache and enabled module-specific logging.

## 0.3.0-rc2

- Required TLS 1.3 with mutual authentication using ML-KEM-1024 and ML-DSA-87.
- Added checks for enrollment directory ownership. Upgrades from RC1
  require fresh pairing on both servers.
