# Contributing to mod_repcache

Read the [code of conduct](CODE_OF_CONDUCT.md). For security concerns,
follow the [private reporting guidance](SECURITY.md) before opening an
issue or pull request.

Git records the author name and email in every commit. Check both before
pushing. Use a GitHub-provided noreply address to keep your email private.
Use synthetic names and reserved example domains in fixtures and reports.

## Making a change

1. Start a topic branch from `develop`. Discuss changes to the peer
   protocol, storage format, public API or enrollment process before
   introducing compatibility requirements.
2. Follow the surrounding code style. Keep request processing bounded
   and exercise failure paths with synthetic inputs. Include a regression
   test for each fix.
3. Run the [platform build and tests](README.md#build-and-verify). For
   replication changes, exercise both node roles and recovery. For changes
   on the request path, compare latency and throughput under the same
   workload before and after the change.
4. Update the relevant guides and add user-visible changes to the
   [changelog](CHANGELOG.md). Leave version changes to the
   [release process](RELEASE.md).
5. Review `git diff --cached` and run `git diff --cached --check`.
   Exclude generated files, keys, private data and machine details.
   Use a short commit subject describing the change.
6. Target the pull request at `develop`. Explain compatibility, failure
   behavior, test results and any checks that remain outstanding.

## Licensing

Only submit material you have the right to contribute under the
[Apache License 2.0](LICENSE).
