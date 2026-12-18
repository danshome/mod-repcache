# SPDX-License-Identifier: Apache-2.0
# Adapted from mod_ja4 build tooling by the mod_repcache contributors.
"""Orchestrate one reviewed release. Never force a ref or replace an asset."""
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import time

from release_version import prepare

REPO = "danshome/mod_repcache"
PACKAGE = "mod_repcache"
STAMP_FILES = {"CMakeLists.txt", "VERSION"}
VERSION = re.compile(r"(0|[1-9][0-9]{0,4})\.(0|[1-9][0-9]{0,4})\.(0|[1-9][0-9]{0,4})(?:-rc([1-9][0-9]{0,5}))?")
SHA = re.compile("[0-9a-f]{40}")


def require(condition, message):
    if not condition:
        raise ValueError(message)


def order(version):
    match = VERSION.fullmatch(version)
    require(match and max(map(int, match.groups()[:3])) <= 65535,
            "Use X.Y.Z or X.Y.Z-rcN with positive N and 16-bit version fields")
    # Stable follows every candidate in that series. Compare RC numbers numerically.
    return (*map(int, match.groups()[:3]), int(match[4] or 1000000))


def run(*args, body=None, pr=False):
    env = os.environ.copy()
    credential = env.pop("RELEASE_PR_TOKEN", "")
    if pr and credential:
        env["GH_TOKEN"] = credential
    env["GH_PROMPT_DISABLED"] = "1"
    result = subprocess.run(args, input=body, env=env, capture_output=True, timeout=180)
    require(result.returncode == 0, "Command failed: " + " ".join(args[:2]))
    return result.stdout


def api(path, payload=None, *, pr=False, method="POST"):
    args = ["gh", "api", "repos/" + REPO + "/" + path]
    data = None
    if payload is not None:
        args.extend(["--method", method, "--input", "-"])
        data = json.dumps(payload).encode()
    return json.loads(run(*args, body=data, pr=pr))


def git(*args):
    return run("git", *args).decode().strip()


def commit(ref):
    ref_type, name = ref.split("/", 1)
    require(ref_type in ("heads", "tags"), "Unsupported ref type")
    matches = api("git/matching-refs/" + ref)
    for item in matches:
        if item["ref"] != "refs/" + ref:
            continue
        obj = item["object"]
        if ref_type == "tags" and obj["type"] == "tag":
            obj = api("git/tags/" + obj["sha"])["object"]
        require(obj["type"] == "commit" and SHA.fullmatch(obj["sha"]), "Expected a commit")
        return obj["sha"]
    return None


def create(ref, sha):
    require(SHA.fullmatch(sha), "Invalid commit")
    if commit(ref) is None:
        api("git/refs", {"ref": "refs/" + ref, "sha": sha})
    require(commit(ref) == sha, "Ref is at another commit. Never rewrite " + ref)


def history():
    releases = []
    page = 1
    while True:
        records = api(f"releases?per_page=100&page={page}")
        releases.extend(records)
        if len(records) < 100:
            break
        page += 1
    live = [r for r in releases if not r["draft"] and r["published_at"]]
    return max(live, key=lambda r: (r["published_at"], r["id"]), default=None), releases


def previous(latest):
    if latest is None:
        return None
    tag = latest["tag_name"]
    require(tag.startswith("v"), "Unexpected release tag")
    order(tag[1:])
    sha = commit("tags/" + tag)
    require(sha, "The latest release tag is missing")
    return sha


def audit(want=None):
    latest, _ = history()
    sha = previous(latest)
    require(commit("heads/main") == sha, "main does not match the latest published release")
    if want:
        require(latest and latest["tag_name"] == "v" + want, "Unexpected latest release")
    print("Verified main at " + sha[:12] if sha else "No release or main branch yet")
    return sha


def tree(sha):
    return api("git/commits/" + sha)["tree"]["sha"]


def candidate(version, base, resume=None):
    """Write only the project version fields on a dedicated branch."""
    branch = "release/" + version
    existing = resume or commit("heads/" + branch)
    require(git("rev-parse", "HEAD") == base and not git("status", "--porcelain", "-uno"),
            "Expected a clean checkout of the selected develop commit")
    if existing and existing != base:
        record = api("git/commits/" + existing)
        require([p["sha"] for p in record["parents"]] == [base],
                "The release branch is based on a different revision. Re-run its original workflow.")
        os.environ["RELEASE_DATE"] = record["committer"]["date"][:10]
    prepare(version)
    files = git("diff", "--name-only", "HEAD").splitlines()
    require(set(files) <= STAMP_FILES, "Version preparation touched an unexpected file")
    if not files:
        result = base
    else:
        entries = [{"path": name, "type": "blob", "mode": "100644",
                    "content": Path(name).read_bytes().decode("utf-8")} for name in files]
        snapshot = api("git/trees", {"base_tree": tree(base), "tree": entries})["sha"]
        if existing:
            require(tree(existing) == snapshot, "Release branch differs from reviewed source")
            result = existing
        else:
            result = api("git/commits", {"message": f"Prepare {PACKAGE} {version}",
                                         "tree": snapshot, "parents": [base]})["sha"]
    if resume:
        require(result == resume, "Unexpected merge head")
    else:
        create("heads/" + branch, result)
    return result


def pull(branch, head, target, base, title):
    """Use only the exact release branch in this repository. Never self-approve."""
    path = f"pulls?state=open&head={REPO.split('/')[0]}:{branch}&base={target}"
    prs = api(path)
    if not prs:
        link = f"https://github.com/{REPO}/compare/{target}...{branch}?expand=1"
        print("If automatic PR creation is unavailable, open this comparison and re-run the job.")
        print(link, flush=True)
        prs = [api("pulls", {"title": title, "head": branch, "base": target,
                             "body": f"Promote the reviewed release branch at {head}. All checks must pass."},
                   pr=True)]
    require(len(prs) == 1, "Expected one release PR")
    number = int(prs[0]["number"])
    print(f"Waiting for PR #{number}. Approve the workflow run in GitHub if prompted.", flush=True)
    deadline = time.monotonic() + 3600
    while time.monotonic() < deadline:
        item = api(f"pulls/{number}")
        require(item["head"]["repo"]["full_name"] == REPO and item["head"]["ref"] == branch
                and item["head"]["sha"] == head and item["base"]["ref"] == target
                and item["base"]["sha"] == base and not item["draft"] and item["state"] == "open",
                "The release PR or its base changed. Inspect it before continuing.")
        runs = api(f"actions/workflows/build.yml/runs?event=pull_request&head_sha={head}&per_page=100")
        matches = [r for r in runs["workflow_runs"]
                   if r["head_branch"] == branch and r["head_sha"] == head
                   and r.get("display_title") == f"PR {number} {head} into {base}"
                   and r["head_repository"]["full_name"] == REPO and r["created_at"] >= item["created_at"]]
        if matches:
            check = max(matches, key=lambda r: r["id"])
            if check["status"] == "completed":
                require(check["conclusion"] == "success", "The release PR build did not pass")
                if item["mergeable"] and item["mergeable_state"] == "clean":
                    outcome = api(f"pulls/{number}/merge",
                                  {"sha": head, "merge_method": "merge", "commit_title": title},
                                  method="PUT")
                    require(outcome["merged"] and SHA.fullmatch(outcome["sha"]), "PR did not merge")
                    return outcome["sha"]
        time.sleep(30)
    raise ValueError("PR checks or required review are pending. Resolve them and re-run.")


def promote(version, base):
    latest, releases = history()
    tag = "v" + version
    prior = previous(latest)
    main = commit("heads/main")
    recovery = os.environ.get("RECOVER_FROM", "")
    if recovery:
        require(SHA.fullmatch(recovery) and prior and recovery != prior and
                api(f"compare/{prior}...{recovery}")["status"] == "ahead" and
                api(f"compare/{recovery}...{base}")["status"] in ("ahead", "identical"),
                "Review and integrate the failed main revision into develop before recovery")
        prior = recovery
    require(not latest or order(version) > order(latest["tag_name"][1:]), "Select a newer version")
    require(all(r["tag_name"] != tag for r in releases),
            "Release or draft exists. Retry the original publish job instead.")
    branch = "release/" + version
    existing = commit("heads/" + branch)
    require(commit("tags/" + tag) is None, "Version already tagged")
    if main != prior:
        require(main, "Missing main")
        record = api("git/commits/" + main)
        parents = [p["sha"] for p in record["parents"]]
        require(prior and len(parents) == 2 and parents[0] == prior, "Unrecognized main history")
        require(existing in (None, parents[1]), "Release branch moved")
        # GitHub may already have deleted the merged branch.
        head = candidate(version, base, resume=parents[1])
        require(tree(head) == record["tree"]["sha"], "Merged source differs from the candidate")
        return main
    require(existing or commit("heads/develop") == base, "Unexpected develop revision")
    head = candidate(version, base)
    if main is None:
        return head
    require(api(f"compare/{main}...{head}")["status"] == "ahead",
            "Integrate the latest main in develop first")
    target = pull(branch, head, "main", main, f"Release {PACKAGE} {version}")
    record = api("git/commits/" + target)
    require([p["sha"] for p in record["parents"]] == [prior, head], "Unexpected main ancestry")
    require(record["tree"]["sha"] == tree(head) and commit("heads/main") == target,
            "Merged source differs from the candidate")
    return target


def reconcile(version, target):
    require(audit(version) == target, "Release moved")
    base = commit("heads/develop")
    comparison = api(f"compare/{base}...{target}")
    if comparison["status"] in ("behind", "identical"):
        return
    branch = "sync/" + version
    create("heads/" + branch, target)
    pull(branch, target, "develop", base, f"Bring {PACKAGE} {version} back to develop")
    require(api(f"compare/{target}...develop")["status"] in ("ahead", "identical"),
            "The published commit is missing from develop")
    require(audit(version) == target, "Release moved during back-merge")


def release_notes(version, revision, latest):
    """Use GitHub's merged PR list and include reviewed project notes."""
    request = {"tag_name": "v" + version, "target_commitish": revision}
    if latest is not None:
        request["previous_tag_name"] = latest["tag_name"]
    generated = api("releases/generate-notes", request)["body"].strip()
    summary = Path("out/notes.md").read_text(encoding="utf-8").strip()
    require(summary, "Missing project notes")
    return summary + ("\n\n" + generated if generated else "") + "\n"


def published_files(version):
    folder = Path("out/assets")
    files = sorted(folder.iterdir())
    source = f"{PACKAGE}-{version}.tar.gz"
    names = {file.name for file in files}
    require(all(file.is_file() and not file.is_symlink() and file.stat().st_size
                for file in files), "Missing, unsafe or empty release input")
    archive = [name for name in names if re.fullmatch(
        re.escape(f"{PACKAGE}-{version}-win64") + r"(?:-VS[0-9]+)?\.zip", name)]
    require(len(archive) == 1 and names == {archive[0], source, "SHA256SUMS", "SHA512SUMS"},
            "Unexpected asset list")
    for algorithm in ("sha256", "sha512"):
        expected = "".join(f"{hashlib.new(algorithm, (folder / name).read_bytes()).hexdigest()}  {name}\n"
                           for name in sorted((source, archive[0])))
        require((folder / (algorithm.upper() + "SUMS")).read_bytes() == expected.encode("ascii"),
                "Asset checksum mismatch")
    return {file.name: "sha256:" + hashlib.sha256(file.read_bytes()).hexdigest() for file in files}


def verify_upload(release, files, *, partial=False):
    assets = release["assets"]
    require(len(assets) == len({asset["name"] for asset in assets}), "Duplicate asset")
    for asset in assets:
        require(asset["state"] == "uploaded" and asset["name"] in files
                and asset["digest"] == files[asset["name"]], "Unexpected remote asset or digest")
    require(partial or len(assets) == len(files), "Missing remote asset")


def publish(version, target):
    """Finish a verified draft. An interrupted run can reuse identical assets."""
    require(SHA.fullmatch(target) and Path("out/commit").read_text().strip() == target,
            "Package is from a different commit")
    files = published_files(version)
    tag = "v" + version
    latest, records = history()
    existing = [r for r in records if r["tag_name"] == tag]
    require(len(existing) <= 1, "Conflicting releases")
    if existing and not existing[0]["draft"]:
        verify_upload(existing[0], files)
        require(audit(version) == target, "Different commit is live")
        return
    require(not latest or order(version) > order(latest["tag_name"][1:]), "Newer release exists")
    head = commit("heads/release/" + version)
    record = api("git/commits/" + target)
    if latest:
        require(len(record["parents"]) == 2, "Expected a checked merge commit")
        tested = record["parents"][1]["sha"]
        require(head in (None, tested) and tree(tested) == record["tree"]["sha"],
                "Release branch or tested source changed")
    else:
        require(head == target, "Initial release branch changed")
    require(commit("heads/main") in ((target,) if latest else (None, target)), "main changed")
    require(commit("tags/" + tag) in (None, target), "Published tags are immutable")
    rc = "-rc" in version
    body = release_notes(version, target, latest)
    title = PACKAGE + " " + version
    if existing:
        draft = existing[0]
        require(draft["target_commitish"] == target and draft["prerelease"] == rc
                and draft["body"] == body and draft["name"] == title,
                "Draft metadata does not match this release")
    else:
        draft = api("releases", {"tag_name": tag, "target_commitish": target,
                                 "name": title, "draft": True, "prerelease": rc,
                                 "body": body})
    require(draft["draft"], "Expected a draft")
    path = "releases/" + str(int(draft["id"]))
    verify_upload(draft, files, partial=True)
    for name in sorted(files.keys() - {a["name"] for a in draft["assets"]}):
        run("gh", "release", "upload", tag, "out/assets/" + name, "--repo", REPO)
    ready = api(path)
    require(ready["draft"] and ready["target_commitish"] == target and ready["tag_name"] == tag
            and ready["body"] == body and ready["name"] == title and ready["prerelease"] == rc, "Draft changed")
    verify_upload(ready, files)
    # Only the very first release bootstraps main directly. Existing main
    # must already be the result of the reviewed PR.
    if latest is None:
        create("heads/main", target)
    require(commit("heads/main") == target, "main moved before publication")
    create("tags/" + tag, target)
    live = api(path, {"draft": False, "make_latest": "false" if rc else "true"}, method="PATCH")
    require(not live["draft"] and live["prerelease"] == rc, "Incorrect publication state")
    verify_upload(live, files)
    require(audit(version) == target, "Post-publication verification failed")
    print("Released https://github.com/" + REPO + "/releases/tag/" + tag)


def main():
    require(os.environ["GITHUB_REPOSITORY"] == REPO, "Wrong repository")
    task = sys.argv[1]
    if task == "audit":
        audit()
        return
    require(os.environ["GITHUB_EVENT_NAME"] == "workflow_dispatch"
            and os.environ["GITHUB_REF"] == "refs/heads/develop",
            "Start releases manually from develop")
    version = os.environ["VERSION_INPUT"]
    order(version)
    base = os.environ["GITHUB_SHA"]
    require(SHA.fullmatch(base), "Expected a full commit ID")
    if task == "promote":
        target = promote(version, base)
        with open(os.environ["GITHUB_OUTPUT"], "a", encoding="ascii") as output:
            output.write("commit=" + target + "\n")
    elif task in ("publish", "reconcile"):
        target = os.environ["RELEASE_COMMIT"]
        require(SHA.fullmatch(target), "Missing release commit")
        if task == "publish":
            publish(version, target)
        else:
            reconcile(version, target)
    else:
        raise ValueError("Unknown release operation")


if __name__ == "__main__":
    try:
        main()
    except (KeyError, ValueError, OSError, subprocess.TimeoutExpired) as error:
        raise SystemExit(str(error)) from None
