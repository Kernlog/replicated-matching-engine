# Those our code includes. They bring in <chrono>, which is as slow to parse as they are.
ASIO_HEADERS = [
    "asio/as_tuple.hpp",
    "asio/awaitable.hpp",
    "asio/buffer.hpp",
    "asio/co_spawn.hpp",
    "asio/connect.hpp",
    "asio/detached.hpp",
    "asio/io_context.hpp",
    "asio/ip/tcp.hpp",
    "asio/post.hpp",
    "asio/read.hpp",
    "asio/steady_timer.hpp",
    "asio/use_awaitable.hpp",
    "asio/write.hpp",
]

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

def _outside_lto(there, lto):
    return select({"DEFAULT": there, "//buck2:mode-lto": lto})

_one_file = rule(
    impl = lambda ctx: [DefaultInfo(ctx.actions.write(ctx.label.name, ['#include "{}"'.format(src) for src in ctx.attrs.srcs]))],
    attrs = {"srcs": attrs.list(attrs.string())},
)

def third_party_library(
        name,
        archive,
        include = "include",
        srcs = [],
        private_include = [],
        defines = [],
        compiler_flags = [],
        fast = False,
        **kwargs):
    """A library from an archive, seen by its users as system headers, so our warnings skip it.

    fast: something waits for its code to run. The rest is built for what ships in lto only: elsewhere
    it is not optimized, and compiled as one file, which reads the headers once.
    """
    location = "$(location :{})/".format(archive)
    files = [":{}[{}]".format(archive, src) for src in srcs]
    if not fast:
        _one_file(name = name + ".cc", srcs = srcs)
        files = _outside_lto([":{}.cc".format(name)], files)
        compiler_flags = compiler_flags + _outside_lto(["-O0"], [])
    native.cxx_library(
        name = name,
        srcs = files,
        preprocessor_flags = ["-I" + location + path for path in private_include + [""]],
        compiler_flags = compiler_flags,
        exported_preprocessor_flags = ["-isystem", location + include] + ["-D" + d for d in defines],
        allow_cache_upload = True,
        archive_allow_cache_upload = True,
        visibility = ["PUBLIC"],
        **kwargs
    )
