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
