"""The CI and toolchain inputs that write bitstreams stay pinned to reviewed bytes.

A movable reference -- an action tag, a base image tag, an unchecked download,
an image pulled by tag -- lets code nobody reviewed run where the netlists and
bitstreams are built. These checks keep each one pinned.
"""

import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WORKFLOWS = sorted((ROOT / ".github" / "workflows").glob("*.yml"))
DOCKERFILE = ROOT / "docker" / "Dockerfile"

_USES = re.compile(r"^\s*(?:-\s*)?uses:\s*(\S+)", re.M)
_SHA_PIN = re.compile(r"^[\w.-]+/[\w./-]+@[0-9a-f]{40}$")


def test_workflows_exist():
    assert WORKFLOWS, "no workflow files found"


def test_every_action_is_pinned_to_a_commit_sha():
    unpinned = []
    for workflow in WORKFLOWS:
        for ref in _USES.findall(workflow.read_text()):
            # Local actions (./path) and docker:// references are not tags.
            if ref.startswith(("./", "docker://")):
                continue
            if not _SHA_PIN.match(ref):
                unpinned.append(f"{workflow.name}: {ref}")
    assert not unpinned, "actions must be pinned to a full commit SHA:\n" + "\n".join(unpinned)


def test_workflow_token_is_read_only_by_default():
    for workflow in WORKFLOWS:
        text = workflow.read_text()
        top = re.search(r"^permissions:\n((?:[ \t]+.*\n)+)", text, re.M)
        assert top is not None, f"{workflow.name}: no top-level permissions block"
        assert "write" not in top.group(1), f"{workflow.name}: top-level token has write access"


def test_toolchain_image_is_consumed_by_digest():
    ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text()
    output = re.search(r"^\s+image:\s*(.+)$", ci.split("outputs:", 1)[1], re.M)
    assert output is not None
    assert "@${{ steps.build.outputs.digest }}" in output.group(1)
    for image in re.findall(r"container:\s*\n\s+image:\s*(.+)", ci):
        assert image.strip() == "${{ needs.toolchain.outputs.image }}", image


def test_jobs_that_pull_the_toolchain_image_can_read_packages():
    # The runner logs in to GHCR with the job's own token. With the
    # read-only default, a job that pulls the private image must be granted
    # packages: read, or the pull fails before any step runs.
    ci = (ROOT / ".github" / "workflows" / "ci.yml").read_text()
    jobs = re.split(r"^  (?=[\w-]+:$)", ci.split("\njobs:\n", 1)[1], flags=re.M)
    pulling = [job for job in jobs if "image: ${{ needs.toolchain.outputs.image }}" in job]
    assert pulling
    for job in pulling:
        assert re.search(
            r"^    permissions:\n(?:      .*\n)*      packages: read$", job, re.M
        ), job.splitlines()[0]


def test_dockerfile_base_image_is_pinned_by_digest():
    froms = re.findall(r"^FROM\s+(\S+)", DOCKERFILE.read_text(), re.M)
    assert froms
    for image in froms:
        assert re.search(r"@sha256:[0-9a-f]{64}$", image), f"unpinned base image {image}"


def test_dockerfile_checks_the_suite_before_extracting_it():
    text = DOCKERFILE.read_text()
    assert re.search(r"^ARG OSS_CAD_SUITE_SHA256=[0-9a-f]{64}$", text, re.M)
    check = text.find("sha256sum -c")
    extract = text.find("tar -xzf /tmp/oss-cad-suite.tgz")
    assert 0 <= check < extract, "the checksum must be verified before the archive is extracted"
