{
    depfiles = "whale_tcc_iface.o: src\\tcc\\whale_tcc_iface.c src\\tcc\\../whale_dbg.h  src\\tcc\\libtcc.c src\\tcc\\tcc.h thirdparty\\tcc-runtime/config.h  src\\tcc\\libtcc.h src\\tcc\\elf.h src\\tcc\\stab.h src\\tcc\\stab.def  src\\tcc\\x86_64-gen.c src\\tcc\\x86_64-link.c src\\tcc\\tcctok.h  src\\tcc\\i386-tok.h src\\tcc\\x86_64-asm.h src\\tcc\\tccpp.c src\\tcc\\tccgen.c  src\\tcc\\tccelf.c src\\tcc\\tccrun.c src\\tcc\\i386-asm.c src\\tcc\\tccasm.c  src\\tcc\\tccpe.c\
",
    depfiles_format = "gcc",
    files = {
        [[src\tcc\whale_tcc_iface.c]]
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