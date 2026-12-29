#!/usr/bin/env python3
"""Lists what a released node contains, as CycloneDX 1.6: the archives Buck2 says it is linked from,
and the packages of the image it runs in. Nothing in it varies between two builds of one commit.

usage: tools/buck2 cquery "kind('^http_archive$', deps(//node:rme_node))" --json \\
         --output-attribute "^(urls|sha256)$" | sbom.py rme_node dpkg-status-directory
"""
import hashlib
import json
import pathlib
import re
import subprocess
import sys
import urllib.parse
import uuid


def archive(attributes):
    url = attributes["urls"][0]
    repo, ref = re.fullmatch(r"https://github\.com/([^/]+/[^/]+)/archive/refs/tags/(.+)\.tar\.gz", url).groups()
    purl = f"pkg:github/{repo.lower()}@{ref}"
    return {
        "type": "library",
        "bom-ref": purl,
        "name": repo.split("/")[1],
        "version": ".".join(re.findall(r"\d+", ref)),
        "purl": purl,
        "externalReferences": [{
            "type": "source-distribution",
            "url": url,
            "hashes": [{"alg": "SHA-256", "content": attributes["sha256"]}],
        }],
    }


def package(status):
    fields = dict(re.findall(r"^(Package|Version|Architecture): (.+)$", status, re.MULTILINE))
    purl = f"pkg:deb/debian/{fields['Package']}@{urllib.parse.quote(fields['Version'])}?arch={fields['Architecture']}&distro=debian-13"
    return {"type": "library", "bom-ref": purl, "name": fields["Package"], "version": fields["Version"], "purl": purl}


def main():
    binary, packages = map(pathlib.Path, sys.argv[1:])
    stamp = subprocess.run([binary.resolve(), "--version"], check=True, capture_output=True, text=True).stdout.strip()
    linked = [archive(attributes) for attributes in json.load(sys.stdin).values()]
    installed = [package(path.read_text()) for path in packages.iterdir() if path.suffix != ".md5sums"]
    if not linked or not installed:
        sys.exit("sbom.py: nothing linked or nothing installed, so the listing would be wrong")
    digest = hashlib.sha256(binary.read_bytes()).hexdigest()
    components = sorted(linked + installed, key=lambda c: c["bom-ref"])
    json.dump({
        "bomFormat": "CycloneDX",
        "specVersion": "1.6",
        "serialNumber": uuid.uuid5(uuid.NAMESPACE_OID, digest).urn,
        "version": 1,
        "metadata": {
            "component": {
                "type": "application",
                "bom-ref": "rme_node",
                "name": "rme_node",
                "version": stamp.split()[1],
                "hashes": [{"alg": "SHA-256", "content": digest}],
                "properties": [{"name": "rme:build", "value": stamp}],
            },
        },
        "components": components,
        "dependencies": [{"ref": "rme_node", "dependsOn": [c["bom-ref"] for c in components]}],
    }, sys.stdout, indent=1)
    print()


if __name__ == "__main__":
    main()
