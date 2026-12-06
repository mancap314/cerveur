"""Write the SBOM (SPDX 2.3, JSON) of a cerveur release: cerveur itself and
the dependencies compiled into it, at the versions deploy/fetch_deps.sh
pins (llhttp by release tag, STC by commit and SHA-256, yyjson by tag and
SHA-256).

  python deploy/sbom.py VERSION > cerveur-VERSION.spdx.json

(A package scanner can't find these: they are fetched by a script, not a
package manager.)
"""
import datetime, hashlib, json, os, re, sys, uuid

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

def pinned():
    src = open(os.path.join(ROOT, "deploy", "fetch_deps.sh"), encoding="utf-8").read()
    get = lambda k: re.search(rf"^{k}=(\S+)", src, re.M).group(1)
    return (get("STC_COMMIT"), get("STC_SHA256"), get("LLHTTP_TAG"), get("YYJSON_TAG"),
            get("YYJSON_C_SHA256"), get("YYJSON_H_SHA256"))

def sha256(path):
    with open(path, "rb") as f: return hashlib.sha256(f.read()).hexdigest()

def main():
    version = sys.argv[1].lstrip("v")
    stc_commit, stc_sha, llhttp_tag, yyjson_tag, yyjson_c_sha, yyjson_h_sha = pinned()
    llhttp_version = llhttp_tag.split("/v")[-1]
    now = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ")
    pkgs = [
        {"SPDXID": "SPDXRef-cerveur", "name": "cerveur", "versionInfo": version,
         "downloadLocation": f"git+https://github.com/mancap314/cerveur@v{version}",
         "licenseConcluded": "MIT", "licenseDeclared": "MIT", "copyrightText": "Copyright (c) 2026 Manuel Capel",
         "supplier": "Person: Manuel Capel", "primaryPackagePurpose": "LIBRARY",
         "externalRefs": [{"referenceCategory": "PACKAGE-MANAGER", "referenceType": "purl",
                           "referenceLocator": f"pkg:github/mancap314/cerveur@v{version}"}]},
        {"SPDXID": "SPDXRef-llhttp", "name": "llhttp", "versionInfo": llhttp_version,
         "downloadLocation": f"git+https://github.com/nodejs/llhttp@{llhttp_tag}",
         "licenseConcluded": "MIT", "licenseDeclared": "MIT", "copyrightText": "NOASSERTION",
         "supplier": "Organization: Node.js", "primaryPackagePurpose": "LIBRARY",
         "externalRefs": [{"referenceCategory": "PACKAGE-MANAGER", "referenceType": "purl",
                           "referenceLocator": f"pkg:github/nodejs/llhttp@{llhttp_tag}"}]},
        {"SPDXID": "SPDXRef-stc", "name": "STC coroutine.h", "versionInfo": stc_commit,
         "downloadLocation": f"https://raw.githubusercontent.com/stclib/stcsingle/{stc_commit}/stc/coroutine.h",
         "checksums": [{"algorithm": "SHA256", "checksumValue": stc_sha}],
         "licenseConcluded": "MIT", "licenseDeclared": "MIT", "copyrightText": "NOASSERTION",
         "supplier": "Organization: stclib", "primaryPackagePurpose": "LIBRARY",
         "externalRefs": [{"referenceCategory": "PACKAGE-MANAGER", "referenceType": "purl",
                           "referenceLocator": f"pkg:github/stclib/stcsingle@{stc_commit}"}]},
        {"SPDXID": "SPDXRef-yyjson", "name": "yyjson", "versionInfo": yyjson_tag,
         "downloadLocation": f"git+https://github.com/ibireme/yyjson@{yyjson_tag}",
         "licenseConcluded": "MIT", "licenseDeclared": "MIT", "copyrightText": "NOASSERTION",
         "supplier": "Person: ibireme", "primaryPackagePurpose": "LIBRARY",
         "comment": f"src/yyjson.c SHA-256 {yyjson_c_sha}, src/yyjson.h SHA-256 {yyjson_h_sha}",
         "externalRefs": [{"referenceCategory": "PACKAGE-MANAGER", "referenceType": "purl",
                           "referenceLocator": f"pkg:github/ibireme/yyjson@{yyjson_tag}"}]},
    ]
    stc_file = os.path.join(ROOT, "stc", "coroutine.h")
    if os.path.exists(stc_file) and sha256(stc_file) != stc_sha:
        sys.exit("stc/coroutine.h is not the pinned version")
    doc = {
        "spdxVersion": "SPDX-2.3", "dataLicense": "CC0-1.0", "SPDXID": "SPDXRef-DOCUMENT",
        "name": f"cerveur-{version}",
        "documentNamespace": f"https://github.com/mancap314/cerveur/releases/v{version}/sbom-{uuid.uuid4()}",
        "creationInfo": {"created": now, "creators": ["Tool: cerveur deploy/sbom.py"]},
        "documentDescribes": ["SPDXRef-cerveur"],
        "packages": pkgs,
        "relationships": [
            {"spdxElementId": "SPDXRef-cerveur", "relationshipType": "STATIC_LINK", "relatedSpdxElement": "SPDXRef-llhttp"},
            {"spdxElementId": "SPDXRef-cerveur", "relationshipType": "STATIC_LINK", "relatedSpdxElement": "SPDXRef-stc"},
            {"spdxElementId": "SPDXRef-cerveur", "relationshipType": "STATIC_LINK", "relatedSpdxElement": "SPDXRef-yyjson"},
        ],
    }
    json.dump(doc, sys.stdout, indent=2)
    print()

if __name__ == "__main__":
    main()
