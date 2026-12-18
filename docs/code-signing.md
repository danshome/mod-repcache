# Code signing policy

## Current status

Windows CI produces **unsigned test packages**. There is no active signing
provider. A passing test run, file metadata and checksums do not authenticate
a publisher. Where policy requires a trusted signature, keep these packages
out of service. Do not disable platform protections to load them.

The Windows module is a native DLL named `mod_repcache.so`. The other
runtime files are `repcache.dll` and `repcache-pair.exe`. The Apache module
runs the peer protocol, the library supplies local storage and the utility
enrolls peers and checks local configuration. The software is distributed
under Apache-2.0. See [operation and removal](operations.md).

## Privacy

Local mode opens no connection to a peer. Pairing and paired operation use
the peer endpoints explicitly selected by the operator. Pairing exchanges
public identity information. Replication includes the configured observation
digests, optional context digests, counts, source indicators, timestamps, ordering and rollover
information. In ordered map mode, configured inputs and state changes
are also exchanged with the peer. Limit these to opaque identifiers and
the minimum metadata needed. The program itself remains local. Private
keys remain on the originating machine. The module
has no telemetry or automatic update service. Operators control Apache
logging, request processing and which digests they provide. Use keyed,
application-scoped digests and treat them as sensitive.

## Proposed release controls

Signing is disabled. Before enabling it, the repository owner must designate
the following roles and publish verified membership or permission group
links on this page. Require multi-factor authentication for all team members
on the source host and signing service.

| Role | Responsibility |
| --- | --- |
| Authors | Maintainers authorized to commit reviewed source and build changes |
| Reviewers | Maintainers who review proposed changes, including all external contributions |
| Approvers | Project owner or explicitly designated release maintainers who inspect and approve each signing request |

1. Verify publisher authorization, provider eligibility, licensing, disclosure
   and release requirements. Link this policy from the project home and each
   download page. Add the provider's required attribution only once approved.
2. Accept artifacts only from a reviewed source revision and a trusted,
   successful CI build. Record the revision, workflow run, artifact identifier
   and pre-signing digest. Build jobs must have no signing credentials. Keep
   peer authentication keys entirely separate from publisher signing.
3. Restrict signing to the three Windows Release binaries above. Check their
   original filenames, product, company and four-part versions. Require
   individual approval and a timestamp. Exclude dependencies and debug files.
4. Extract the signed result into a fresh directory. Verify the expected
   publisher, Windows trust, timestamp, version and exact package contents.
   Discard the unsigned archive's manifests and generate SHA-256 and SHA-512
   checksums for the final ZIP. Re-run the two-node, failure recovery and
   Windows service tests against that same ZIP before release. Publish only
   the tested bytes. Retain the approvals, digests and test evidence.
5. If a signature, timestamp, origin or test fails, stop distribution and
   investigate. Withdraw affected versions if needed and notify the signing
   provider privately if misuse is suspected.

### Windows verification

Run PowerShell 7 with a trusted Windows SDK `signtool.exe` on the path.
For a future signed release, obtain the approved signing certificate's
SHA-256 fingerprint independently of the download. Update a pin only after
verifying a publisher key change.

```powershell
./ci/verify-runtime.ps1 -Root ./staging -Version (Get-Content ./VERSION -Raw).Trim() -Mode Signed -SignerSha256 $approvedSigner
```

The build uses `-Mode Unsigned` for its inputs and verifies that the signed
check rejects them. A successful unsigned check never authorizes deployment.

### Candidate provider

[SignPath Foundation](https://signpath.org/apply) is under consideration.
Review its [terms](https://signpath.org/terms) before applying, including
the existing release and project reputation requirements. The
[artifact configuration draft](signpath-draft.xml) describes the outer
CI artifact and nested runtime ZIP. Supply the three-part version from
the reviewed source tag. Its presence does not enable any signing workflow.

The [file format reference](https://docs.signpath.io/artifact-configuration/reference)
lists common Windows PE extensions and omits Apache's `.so` suffix. Obtain
provider confirmation and verify the installed filename on Windows before
enabling this configuration. Schema validation alone cannot establish that
the provider will accept or sign the file.
