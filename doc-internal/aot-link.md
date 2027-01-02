# Host linking without a system toolchain

`whale-link <generated.c> <executable>` is an internal tool shipped beside
`whalec` on 64-bit Windows and Linux. Its only input language is the
header-free translation unit produced by this version of the emitter. The
host TinyCC backend uses the host calling convention, including Win64 on PE.
Cross-target objects still use the separate target-specific drivers.

The tool is linked with the same static runtime that an SDK user would link.
That creates a template with OS startup, imports, and a pair of reserved
regions for the application's machine instructions and data. This keeps the
CRT, platform-specific linker and static archives out of the user's build.
Each region has a 4 MiB budget. Larger programs can use an external compiler.

1. TinyCC compiles the translation unit with `WHALE_AOT_NO_MAIN`. It assigns
   virtual addresses in the two regions and binds only the explicit runtime
   ABI. All calls stay in the same executable. The linker resolves branch
   displacements and records the data offsets of address initializers.
2. The tool writes the relocated sections into **a copy** of its own template.
   A missing entry, unresolved reference, unsupported relocation, or exceeded
   size limit must fail before opening the destination for writing.
3. The OS loads the new file normally with ASLR. Startup adds the load base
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
