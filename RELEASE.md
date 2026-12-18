# Release mod_repcache

Use the [Release action](https://github.com/danshome/mod-repcache/actions/workflows/release.yml) on `develop`. The normal path is a reviewed change in `develop`, a versioned branch, a checked pull request to `main`, a published release and a pull request back to `develop`.

**The commit on main must be the commit behind the most recently published tag.** Count release candidates as well as stable releases. GitHub’s Latest badge can still point to the stable release. A draft has no effect on that comparison. Keep the repository’s existing visibility.

## Before cutting a release

1. Merge feature and fix PRs into `develop`. Check that the required builds pass. Review the diff and PR titles for private information. GitHub uses the merged changes to generate public-facing notes.
2. Choose a new version such as `0.3.0-rc3`. Enter it without the leading `v`. Use `X.Y.Z-rcN` for a candidate, starting with 1, or `X.Y.Z` for a stable release. Version components have no leading zeroes. Never reuse or move a published tag.
3. From **Actions → Release → Run workflow**, select `develop`, enter the version and leave **publish** unchecked. Inspect the unpublished `preview-only` artifact and the test results. This run changes no remote branches, tags, releases or permissions. The preview contains project notes. GitHub adds the merged-change summary at publication.
4. Run **Release** again from the same revision and check **publish**. Keep the Actions run open for any required PR checks. Avoid concurrent release operations or unrelated changes to `main`.

## What happens during publication

- The action prepares `VERSION` and the numeric CMake project version on `release/<version>`, based on the selected commit. It refuses a conflicting tag, stale branch, unexpected version edits or a base that does not contain the last release.
- When `main` exists, the action opens or reuses the release PR into `main`. GitHub must report a successful build on the exact head and a clean merge state. The action merges by PR, compares the resulting tree to the candidate and rebuilds that exact merge commit. The first release of a new project instead tests the candidate and creates `main` when the verified draft is ready.
- Linux and macOS tests, memory checks, Windows Debug and Release, and two independent Windows service tests must pass. The upload uses the exact runtime ZIP exercised by both services. The separate SDK and debug files stay out of this release. Call out compatibility, peer enrollment, key rotation and data recovery changes in the reviewed PR descriptions.
- The action creates a source archive, the Windows package, `SHA256SUMS` and `SHA512SUMS`. It combines project notes with GitHub’s generated notes since the previous publication, stages a draft, checks each uploaded digest and creates `v<version>` at the tested commit. The Windows files are unsigned. Review checksums independently before installing.
- Publication marks candidates as prereleases. The run checks the live assets, the tag and `main`, then merges the release back into `develop` through a checked PR when needed. GitHub may delete the release branch after merging. The action verifies the merge parents and tree. Back-merges use a disposable `sync/<version>` branch.

## Permissions and PRs

The default token has read access during builds. Only the release jobs that create refs, manage PRs or publish need write access. The action never approves its own changes or disables repository protection. If the repository restricts automated PR creation, use the comparison link printed in the log to open the indicated PR yourself and re-run the failed job. Keep the exact branch names and leave the merge to the action.

For unattended PR creation, a maintainer can configure `RELEASE_PR_TOKEN` with permission to open PRs in this repository. The workflow uses it only for PR creation. Otherwise it tries the built-in token. GitHub may ask a maintainer to select **Approve workflows to run** on a generated PR. This starts checks and does not approve the code. Never supply credentials in release inputs, files or comments.

## Recovery and verification

GitHub updates a protected branch and publishes a release in separate steps. During that interval, or after a failed final build, `main` can temporarily be ahead of the latest tag. Treat the run as incomplete. Do not deploy that revision. Re-run the failed jobs in the original run after resolving any transient issue. Confirm that the release branch and its base have not moved. Existing assets must match byte for byte. A conflicting draft, tag or changed base requires maintainer review.

If a draft upload was interrupted, review the draft and any incomplete asset before retrying. Only a maintainer may remove an incomplete draft asset. The action refuses to replace it. If a post-merge build failure needs a code change, bring the failed `main` revision into `develop` through a reviewed PR, merge the fix and choose a higher, unused version. Set **recover_from** to the full SHA of that failed `main` revision. The action checks that it descends from the last release and is already in `develop`. Leave this field empty for normal releases.

If publication succeeded and the back-merge failed, retry only **reconcile**. If the release itself is faulty, prepare a corrected version through the same process. Do not reset `main`, retag a commit or replace published files.

Run **Actions → Verify release** after recovery. The check also runs for independent updates to `main` and published releases. The publication job runs its own check because events created by the built-in token can suppress follow-up workflow runs.

For an independent local check, authenticate the GitHub CLI with read access and run these commands from a clean checkout of `develop`.

```sh
GITHUB_REPOSITORY=danshome/mod-repcache python3 -B ci/release.py audit
python3 -B -m unittest discover -s ci -p 'test_release*.py' -v
```
