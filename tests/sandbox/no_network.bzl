def _impl(ctx: AnalysisContext) -> list[Provider]:
    # Without a network even localhost is unreachable; with one, a closed port refuses. Not uploaded
    # to the cache, or a pass from an isolated machine would vouch for one that is not.
    log = ctx.actions.declare_output("canary.log")
    ctx.actions.run(
        ["bash", "-c", '! (exec 3<>/dev/tcp/127.0.0.1/9) 2> "$1" && grep "Network is unreachable" "$1" || { echo "a build action can open sockets" >&2; cat "$1" >&2; exit 1; }', "--", log.as_output()],
        category = "network_canary",
    )
    return [DefaultInfo(log), ExternalRunnerTestInfo(type = "canary", command = ["cat", log], labels = ctx.attrs.labels)]

_no_network_test = rule(
    impl = _impl,
    attrs = {"labels": attrs.list(attrs.string())},
)

def no_network_test(name, **kwargs):
    # tools/buck2 says so when this machine cannot take the network away.
    if read_config("rme", "network", "all") == "none":
        _no_network_test(name = name, **kwargs)
