{
    depfiles = "libregexp.o: src\\libregexp.c src\\cutils.h src\\libregexp.h  src\\libunicode.h src\\libregexp-opcode.h\
",
    depfiles_format = "gcc",
    files = {
        [[src\libregexp.c]]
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