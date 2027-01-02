# Host linking without a system toolchain

`JS_WhaleAOTBuild` takes trusted, header-free C from `JS_WhaleAOTEmitBuffer`.
The caller receives the finished bytes in memory and releases them with
`free`. A null target selects the host calling convention, including Win64
on PE. Each cross-target compiler has private state and emits an ELF object.
The standalone `whale-link <generated.c> <executable>` command uses the same API.

At build time, `whale-aot-runtime` links the vendored runtime with JIT and
offline compilation disabled. This creates a template with OS startup, imports, and a pair of reserved
regions for the application's machine instructions and data. This keeps the
CRT, platform-specific linker and static archives out of the user's build.
Each region has a 4 MiB budget. Larger programs can use an external compiler.

1. `tools/embed_runtime.py` runs the template's `--describe` mode, checks
   both slots, normalizes symbol addresses to a common page and embeds the
   image without the zero-filled slots. A cross-built template can run with
   `WHALE_TEMPLATE_RUNNER="qemu-aarch64 -L /usr/aarch64-linux-gnu"`.
2. TinyCC compiles the translation unit with `WHALE_AOT_NO_MAIN`. It assigns
   virtual addresses in the two regions and binds only the explicit runtime
   ABI. All calls stay in the same executable. The linker resolves branch
   displacements and records the data offsets of address initializers.
3. The extension writes the relocated sections into a fresh in-memory image.
   A missing entry, unresolved reference, unsupported relocation, or exceeded
   size limit must fail before opening the destination for writing.
4. The OS loads the new file normally with ASLR. Startup adds the load base
   to the recorded pointers in writable data, registers Windows unwind info,
   then calls `whale_program(argc, argv)`. Text stays read-only and executable.
   This path needs no compiler invocation, files beside the program, temporary
   extraction, source interpretation or executable-memory allocation.

Run `python tests/aot/verify_link.py <bin-directory>` after building the tool.
This checks the tool in isolation, including immutable text, data pointers,
stack probes, argument forwarding, repeated executions, and link diagnostics.
The CLI tests additionally cover the emitter and the runtime together.
For cross-built Linux ARM64 tools, append the absolute path to
`qemu-aarch64` followed by `-L <target-sysroot>`. The test starts both the
host linker and each resulting executable under the supplied runner.
