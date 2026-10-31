{
    depfiles = "quickjs.o: src\\quickjs.c src\\cutils.h src\\list.h src\\quickjs.h  src\\libregexp.h src\\libunicode.h src\\dtoa.h src\\whalejs.h  src\\whale_dbg.h src\\whale_jit.h src\\quickjs-c-atomics.h  src\\quickjs-atom.h src\\quickjs-opcode.h src\\builtin-array-fromasync.h  src\\builtin-iterator-zip-keyed.h src\\builtin-iterator-zip.h\
",
    depfiles_format = "gcc",
    files = {
        [[src\quickjs.c]]
    },
    values = {
        [[C:\Program Files\mingw64\bin\x86_64-w64-mingw32-gcc]],
        {
            "-m64",
            "-fvisibility=hidden",
            "-O3",
            "-std=c11",
            "-Isrc",
            [[-Isrc\tcc]],
            [[-Ithirdparty\tcc-runtime]],
            "-DTCC_TARGET_PE",
            "-DTCC_TARGET_X86_64",
            "-DWHALE_JIT_AVAILABLE",
            "-D_GNU_SOURCE",
            "-DWIN32_LEAN_AND_MEAN",
            "-D_WIN32_WINNT=0x0601",
            "-DWHALE_DEBUG",
            "-DNDEBUG"
        }
    }
}