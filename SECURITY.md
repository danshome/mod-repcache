# Security

The peer protocol is designed for a trusted pair on a restricted private
network. Use synthetic data for development and verification.
Keep secrets, keys, traffic, authentication data and machine identifiers out of tests,
issues, commit history and build artifacts. Report security concerns privately to
the maintainers. Use **Security > Report a vulnerability** on GitHub when available.
Keep details out of public issues and pull requests. Include a minimal synthetic reproduction and affected versions.

Keep the pairing directory accessible only to the service identity and
trusted administrators. Never expose the peer listener to public traffic.
Each member can contribute observations. Compromise of either member requires
isolation of both peers and fresh pairing with new identities.

Before using a candidate in service, verify the packaged build on the target
platform. Exercise both restart orders, peer loss and recovery, stale messages,
wrong identity, renewal, clock skew, capacity, sustained load, and local policy
for unconfirmed results. Check the actual network path between two machines
and the service identity's permissions. An isolated loopback test does not
establish these conditions. Counters are volatile and are unsuitable as
durable records or an authentication authority.

Treat an ordered map program as privileged server configuration. It must
be administrator-controlled and inaccessible through HTTP. Do not pass
unfiltered client headers or credentials to the map. The restricted Lua
environment and resource limits mitigate errors in trusted programs.
Never execute externally supplied programs.
