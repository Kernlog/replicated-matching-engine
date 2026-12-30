def github_archive(name, repo, ref, prefix, sha256, files = []):
    native.http_archive(
        name = name,
        # In the path, so that another version changes the commands of all that see its headers.
        out = "{}-{}".format(repo.split("/")[1], sha256[:12]),
        urls = ["https://github.com/{}/archive/refs/tags/{}.tar.gz".format(repo, ref)],
        sha256 = sha256,
        strip_prefix = prefix,
        sub_targets = files,
    )

def third_party_library(name, archive, include = "include", srcs = [], private_include = [], defines = [], **kwargs):
    """A library from an archive, seen by its users as system headers, so our warnings skip it."""
    location = "$(location :{})/".format(archive)
    native.cxx_library(
        name = name,
        srcs = [":{}[{}]".format(archive, src) for src in srcs],
        preprocessor_flags = ["-I" + location + path for path in private_include],
        exported_preprocessor_flags = ["-isystem", location + include] + ["-D" + d for d in defines],
        allow_cache_upload = True,
        archive_allow_cache_upload = True,
        visibility = ["PUBLIC"],
        **kwargs
    )
