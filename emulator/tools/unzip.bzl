"""Bazel rule to extract a prebuilt archive into a directory using 7za."""

def _unzip_impl(ctx):
    root = ctx.actions.declare_directory(ctx.attr.name)
    args = ctx.actions.args()
    args.add("x")
    args.add(ctx.file.zipfile.path)
    args.add("-o" + root.path)
    args.add_all(["-y", "-bd", "-bso0", "-bsp0"])

    # macOS .framework symlinks cause remote cache prefetch races (b/549452043).
    # Only enforce no-remote on macOS targets so that cross-compiling for
    # Windows with a Windows execution platform executes 7za.exe on RBE instead
    # of failing to execute the PE binary locally on Linux.
    exec_reqs = {}
    if ctx.target_platform_has_constraint(ctx.attr._macos_constraint[platform_common.ConstraintValueInfo]):
        exec_reqs["no-remote"] = "1"

    ctx.actions.run(
        outputs = [root],
        inputs = [ctx.file.zipfile],
        arguments = [args],
        mnemonic = "Extracting",
        executable = ctx.executable._zip,
        execution_requirements = exec_reqs,
    )

    return [
        DefaultInfo(
            files = depset(direct = [root]),
        ),
    ]

unzip = rule(
    _unzip_impl,
    attrs = {
        "zipfile": attr.label(
            allow_single_file = True,
            mandatory = True,
        ),
        "_zip": attr.label(
            default = Label("@goldfish_build//rules:7za"),
            cfg = "exec",
            executable = True,
        ),
        "_macos_constraint": attr.label(
            default = Label("@platforms//os:macos"),
        ),
    },
)
