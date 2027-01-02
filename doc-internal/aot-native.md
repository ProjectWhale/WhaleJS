# Issue 5 — offline compilation contract

The default driver derives an output stem from its first source file. It compiles
TypeScript with the built-in frontend first. An explicit bridge or --ts external
selects the installed TypeScript implementation. --ts simple never launches Node.
An unsupported syntax can select the bridge in automatic mode. Type failures of
supported declarations remain errors.

The delivery unit on supported Linux and Windows hosts is an executable.
The sibling whale-link builds it offline using the bundled TinyCC and a runtime
already linked for this host. --cc selects a system C driver. Both consume the
same self-contained translation unit. This file defines main by default.
WHALE_AOT_NO_MAIN leaves whale_program for embedding. --emit-c requests only
C and a header. --target preserves relocatable objects for cross development.
A matching native target also builds the host executable. libwhalejs-aot.a
contains all engine and JIT objects needed by generated C. The core library and
the TS extension remain independently usable.

The compiler uses QuickJS's checked stack-depth map to give temporaries fixed
C locations. Loads, stores, branches, constants, results and numeric expressions
are visible in the emitted code. A borrowed frame exposes the argument, local,
temporary and constant slots. Its JSValue layout follows the target ABI.
Dynamic calls, coercion and properties need the runtime's JS semantics.
When crossing into a potentially throwing operation the engine must be able to
reconstruct the live slots and the correct source position. Resumable constructs
use the engine's exception and suspension protocol. The native code decides
where execution continues. Code generated for pure arithmetic may bypass this
frame after guards. Self calls require an exact, side-effect-free identity check.
A miss enters the generated general body before any observable work.

The unit image carries the QuickJS function tree, closure descriptors, relocated
atoms, constants, module records and debug locations. A private format version
replaces every instruction stream by a terminated list of (position, atom)
pairs. The reader allocates a zeroed location map for source offsets and atom
operands. It cannot be executed as bytecode. An incomplete native table must
fail closed. The runtime binds the native entries before evaluation, with the
online compiler disabled. Verify
that compilation covers every static function, including module entry points.
Only genuinely dynamic code such as eval needs to be parsed at runtime.

Run tests/aot/verify_native.py against the build directory. It checks the reported
fib and discarded-expression regressions, compiles a multi-module workload in
both environments, and compares independent binaries with Node. The workload
is deterministic and crosses callback, closure, object ownership and exception
boundaries. Test an isolated manual link without a core archive or SDK headers.
