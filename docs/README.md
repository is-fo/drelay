# docs/ — the written record

Three subjects, three directories. Each one is a working log as much as a specification:
the wrong reading is often kept, with the measurement that killed it beside it.

| directory | subject | start here |
|---|---|---|
| [`hook/`](hook/) | the game client and the hook — split into the **legacy JIT build** ([`hook/jit/`](hook/jit/)), the **NativeAOT build** ([`hook/aot/`](hook/aot/)) and the build-independent research and design ([`hook/general/`](hook/general/)) | [`hook/README.md`](hook/README.md) — the structure, the dating rule, and the two offline assets the citations lean on |
| [`bridge/`](bridge/) | the relay↔hook bridge: the Java side's control channel and the plan for it | [`bridge/JAVA-BRIDGE.md`](bridge/JAVA-BRIDGE.md) |
| [`proxy/`](proxy/) | the relay itself: the protocol, the injection path, WinDivert, and the Autonexus module | [`proxy/PROTOCOL.md`](proxy/PROTOCOL.md) |

**Which hook directory applies?** The client changed toolchain on 2026-10-25: it stopped
being a managed .NET assembly. Documents created before 2026-11-25 describe the JIT build
and live in [`hook/jit/`](hook/jit/), unless they are general design docs — those are in
[`hook/general/`](hook/general/), next to everything that is not about a particular build.
Everything after the cutover is the NativeAOT build, [`hook/aot/`](hook/aot/). The two AOT
plan documents predate the cutover and sit with the build they describe.

The code index — what builds, what runs, and what evidence exists — is
[`hook/README.md`](../hook/README.md). The session scratch tree the citations point into
(`hook/work/`, including the 5.8.2 decompile) is **not committed** and may not exist on
your machine; [`hook/README.md`](hook/README.md) says what to do about that.
