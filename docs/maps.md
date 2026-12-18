# Ordered rewrite maps

Use this mode when a single counter cannot express the required atomic
operation. The module embeds a pinned Lua runtime and runs a local program
inside the primary Apache worker. The other node receives the resulting
changes. No external process, network service or interpreter is needed.

Load mod_rewrite and mod_repcache. Follow the pairing instructions in the
README. In the same server context, configure the peer, the local program
and the internal map in this order.

```apache
RepCachePeer "C:/ProgramData/RepCache"
RepCacheMap "conf/example.lua"
RewriteMap shared int:repcache
```

Both peers must have byte-identical programs. The handshake compares their
SHA-256 digests before synchronization. A counter-only peer or a different
program cannot join. Use a coordinated drain and restart for a program
change. Losing both volatile copies resets the data. Rolling restarts with
an unchanged program restore a snapshot from the surviving node.

The module returns a decimal integer from 0 through 254. The literal `E`
signals an unavailable result, an invalid argument, a failed program or a
resource limit. Check `REPCACHE_STATUS` and `REPCACHE_REASON` in local
diagnostics. Never treat a timeout as proof that an update did not occur.
Call the map only once per intended operation. Use trusted rewrite
conditions, avoid recursive redirects and handle the error case explicitly.
Direct counter inputs are inactive in this mode.

## Example

A program returns one function accepting a bounded printable ASCII key
and UTC time in integer milliseconds. This example counts a synthetic
event and returns 1 on the fourth event within the fixed lifetime.

```lua
return function(input, now)
    if input ~= "event" then return 255 end
    local text, expires = cache.get("sample")
    local n = tonumber(text or "0") + 1
    cache.put("sample", tostring(n), expires and expires - now or 60000)
    return n >= 4 and 1 or 0
end
```

The local file must be trusted UTF-8 or ASCII Lua source under administrator
control. Keep it outside document roots. Give it only application-scoped
digests and the minimum additional fields required. Neither member should
log raw map keys. The paired nodes exchange inputs and changes over mutual
TLS. No code is accepted from the network.

## API and bounds

- `cache.get(key)` returns the value and absolute expiry in milliseconds, or
  nil. Reading never extends the lifetime.
- `cache.put(key, value, ttl_ms [, weight])` stages a value for 1 through
  86,400,000 ms. Weight defaults to 1 and is bounded to 0 through 65,536.
  `cache.put(key, nil)` stages a deletion.
- `cache.total(prefix)` returns the row count and sum of weights for a
  single first character. Reads include changes staged by the same call.
- Each invocation starts with a fresh interpreter. It exposes selected
  base, string and table functions. No filesystem, process, module loader
  or networking APIs are exposed. Only administrator-authored code is supported.
- Inputs accept 1 through 256 printable non-space ASCII bytes. Keys accept
  up to 96 letters, digits or characters from `_.:-`. Values are binary
  strings up to 64 KiB. A transaction can update 512 keys within 192 KiB.
  A program is limited to 128 KiB of source. Each call has a 4 MiB Lua
  allocation limit and a two-million-instruction budget. The record
  budget is 64 MiB including accounting overhead. Allow additional process
  memory for indexes and snapshot transfer.
- Script errors, unsupported return values and rejected change sets leave
  prior rows intact. The primary orders requests from both servers. A
  confirmed result requires application of the corresponding changes on
  both members. The normal peer timeout, recovery and outage behavior
  applies. The probe entry count represents active map rows.
