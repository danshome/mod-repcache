# SPDX-License-Identifier: Apache-2.0
# Adapted from mod_ja4 build tooling by the mod_repcache contributors.
"""Exercise release safety without credentials, remote branches or uploads."""
import hashlib
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import release as r

OLD = "a" * 40
HEAD = "b" * 40
MERGE = "c" * 40
BASE = "d" * 40
VERSION = "2.0.0-rc10"
BRANCH = "release/" + VERSION
TAG = "v" + VERSION
PREVIOUS = {"id": 2, "published_at": "2025-01-01", "tag_name": "v1.0.0", "draft": False}


class ReleaseTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.start = Path.cwd()
        self.addCleanup(os.chdir, self.start)
        os.chdir(self.temp.name)

    def test_input_and_order(self):
        self.assertLess(r.order("2.0.0-rc9"), r.order(VERSION))
        self.assertLess(r.order(VERSION), r.order("2.0.0"))
        for bad in ("v1.2.3", "1.02.3", "0.1.2-rc0", "1.2.3\n", "1.2.3/x",
                    "1.2.3-rc01", "$(id)", "1.2.3+unstable", "65536.0.0"):
            with self.assertRaises(ValueError):
                r.order(bad)

    def test_latest_uses_publication_date_including_candidates(self):
        latest = dict(PREVIOUS, id=3, tag_name=TAG, published_at="2025-01-02", prerelease=True)
        draft = dict(PREVIOUS, published_at=None, draft=True)
        with patch.object(r, "api", return_value=[PREVIOUS, draft, latest]):
            self.assertEqual(r.history()[0], latest)

    def test_audit_requires_exact_tag_not_ancestor(self):
        with patch.object(r, "history", return_value=(PREVIOUS, [])):
            with patch.object(r, "commit", side_effect=[OLD, HEAD]), self.assertRaises(ValueError):
                r.audit()
            with patch.object(r, "commit", side_effect=[OLD, OLD]):
                self.assertEqual(r.audit(), OLD)
        with patch.object(r, "history", return_value=(None, [])):
            with patch.object(r, "commit", return_value=None):
                self.assertIsNone(r.audit())

    def test_tag_peeling_and_no_overwrite(self):
        annotated = [{"ref": "refs/tags/" + TAG, "object": {"type": "tag", "sha": HEAD}}]
        with patch.object(r, "api", side_effect=[annotated, {"object": {"type": "commit", "sha": MERGE}}]):
            self.assertEqual(r.commit("tags/" + TAG), MERGE)
        with patch.object(r, "commit", return_value=OLD), patch.object(r, "api") as write:
            with self.assertRaises(ValueError):
                r.create("tags/" + TAG, MERGE)
            write.assert_not_called()

    def test_only_matching_successful_pr_can_merge(self):
        details = {"head": {"repo": {"full_name": r.REPO}, "sha": HEAD, "ref": BRANCH},
                   "base": {"ref": "main", "sha": OLD}, "draft": False, "state": "open",
                   "created_at": "2025-01-02", "mergeable": True, "mergeable_state": "clean"}
        build = {"id": 4, "display_title": f"PR 1 {HEAD} into {OLD}", "head_sha": HEAD, "head_branch": BRANCH,
                 "head_repository": {"full_name": r.REPO}, "created_at": "2025-01-03",
                 "status": "completed", "conclusion": "success"}
        for change in ({"draft": True}, {"head": dict(details["head"], sha=BASE)},
                       {"base": dict(details["base"], sha=BASE)}):
            with patch.object(r, "api", side_effect=[[{"number": 1}], dict(details, **change)]):
                with self.assertRaises(ValueError):
                    r.pull(BRANCH, HEAD, "main", OLD, "Release")
        for conclusion in ("skipped", "failure", "cancelled", "success"):
            answers = [[{"number": 1}], details, {"workflow_runs": [dict(build, conclusion=conclusion)]},
                       {"merged": True, "sha": MERGE}]
            with patch.object(r, "api", side_effect=answers) as request:
                if conclusion == "success":
                    self.assertEqual(r.pull(BRANCH, HEAD, "main", OLD, "Release"), MERGE)
                    self.assertEqual(request.call_args.args[1]["sha"], HEAD)
                else:
                    with self.assertRaises(ValueError):
                        r.pull(BRANCH, HEAD, "main", OLD, "Release")
                    self.assertEqual(request.call_count, 3)

    def test_release_branch_is_immutable(self):
        with patch.object(r, "commit", return_value=HEAD), patch.object(r, "git", side_effect=[BASE, ""]):
            with patch.object(r, "api", return_value={"parents": [{"sha": OLD}]}):
                with self.assertRaisesRegex(ValueError, "different revision"):
                    r.candidate(VERSION, BASE)

    def test_reject_existing_or_older_publication(self):
        with patch.object(r, "history", return_value=(PREVIOUS, [PREVIOUS])), \
                patch.object(r, "commit", return_value=OLD), patch.object(r, "candidate") as cut:
            for v in ("0.9.9", "1.0.0", "1.0.0-rc9"):
                with self.assertRaises(ValueError):
                    r.promote(v, BASE)
            cut.assert_not_called()

    def test_checked_promotion_and_resume(self):
        refs = {"heads/main": OLD, "heads/develop": BASE, "tags/v1.0.0": OLD}
        record = {"parents": [{"sha": OLD}, {"sha": HEAD}], "tree": {"sha": BASE}}

        def api(path):
            return {"status": "ahead"} if path.startswith("compare/") else record

        with patch.object(r, "history", return_value=(PREVIOUS, [PREVIOUS])), \
                patch.object(r, "commit", side_effect=refs.get), patch.object(r, "api", side_effect=api), \
                patch.object(r, "candidate", return_value=HEAD), patch.object(r, "tree", return_value=BASE):
            def merge(*args):
                refs["heads/main"] = MERGE
                refs["heads/" + BRANCH] = HEAD
                return MERGE

            with patch.object(r, "pull", side_effect=merge) as call:
                self.assertEqual(r.promote(VERSION, BASE), MERGE)
                self.assertEqual(r.promote(VERSION, BASE), MERGE)
                call.assert_called_once()
                del refs["heads/" + BRANCH]
                self.assertEqual(r.promote(VERSION, BASE), MERGE)
                record["tree"]["sha"] = OLD
                with self.assertRaisesRegex(ValueError, "Merged source"):
                    r.promote(VERSION, BASE)

    def assets(self):
        path = Path("out/assets")
        path.mkdir(parents=True)
        Path("out/commit").write_text(MERGE + "\n")
        Path("out/notes.md").write_text("Summary\n")
        files = [r.PACKAGE + "-" + VERSION + ext for ext in ("-win64.zip", ".tar.gz")]
        for name in files:
            (path / name).write_bytes(name.encode())
        for alg in ("sha256", "sha512"):
            (path / (alg.upper() + "SUMS")).write_text("".join(
                f"{hashlib.new(alg, name.encode()).hexdigest()}  {name}\n" for name in sorted(files)),
                newline="\n")
        return r.published_files(VERSION)

    def test_tamper_and_extra_uploads(self):
        files = self.assets()
        entries = [{"name": k, "digest": v, "state": "uploaded"} for k, v in files.items()]
        r.verify_upload({"assets": entries}, files)
        for invalid in (entries[1:], entries * 2, [dict(entries[0], digest="wrong")] + entries[1:]):
            with self.assertRaises(ValueError):
                r.verify_upload({"assets": invalid}, files)
        extra = Path("out/assets/unexpected")
        extra.write_bytes(b"extra")
        with self.assertRaises(ValueError):
            r.published_files(VERSION)
        extra.unlink()
        Path("out/assets/SHA512SUMS").write_text("mismatch")
        with self.assertRaises(ValueError):
            r.published_files(VERSION)

    def test_publication_orders_draft_verification_tag_and_audit(self):
        files = self.assets()
        calls = []
        draft = {"draft": True, "assets": [], "target_commitish": MERGE,
                 "id": 1, "tag_name": TAG, "prerelease": True, "body": "summary"}
        refs = {"heads/main": MERGE, "heads/" + BRANCH: HEAD}

        def api(path, payload=None, **kwargs):
            if path.startswith("git/commits/"):
                return {"parents": [{"sha": OLD}, {"sha": HEAD}], "tree": {"sha": BASE}}
            if path == "releases/generate-notes":
                self.assertEqual(payload["previous_tag_name"], "v1.0.0")
                return {"body": "Changes"}
            if path == "releases":
                self.assertIn("Changes", payload["body"])
                self.assertTrue(payload["draft"])
                draft.update(payload)
                calls.append("draft")
            elif path == "releases/1" and payload is None:
                calls.append("verified")
            else:
                self.assertEqual(payload, {"draft": False, "make_latest": "false"})
                self.assertEqual(kwargs["method"], "PATCH")
                draft["draft"] = False
                calls.append("published")
            return draft

        def upload(*args):
            name = Path(args[4]).name
            draft["assets"].append({"name": name, "digest": files[name], "state": "uploaded"})
            calls.append("upload")

        with patch.object(r, "history", return_value=(PREVIOUS, [])), \
                patch.object(r, "tree", return_value=BASE), patch.object(r, "commit", side_effect=refs.get), \
                patch.object(r, "api", side_effect=api), patch.object(r, "run", side_effect=upload), \
                patch.object(r, "create", side_effect=lambda ref, sha: calls.append(ref)), \
                patch.object(r, "audit", side_effect=lambda version: calls.append("audit") or MERGE):
            r.publish(VERSION, MERGE)
        self.assertEqual(calls, ["draft"] + ["upload"] * 4 + ["verified", "tags/" + TAG, "published", "audit"])


if __name__ == "__main__":
    unittest.main()
