{
    depfiles = "qjs.o: src\\qjs.c src\\cutils.h src\\quickjs.h src\\quickjs-libc.h  src\\whalejs.h\
",
    depfiles_format = "gcc",
    files = {
        [[src\qjs.c]]
    },
    values = {
        [[C:\Program Files\mingw64\bin\x86_64-w64-mingw32-gcc]],
        {
            "-m64",
            "-fvisibility=hidden",
            "-O3",
            "-std=c11",
            [[-Isrc\tcc]],
            "-Isrc",
            "-D_GNU_SOURCE",
            "-DWIN32_LEAN_AND_MEAN",
            "-D_WIN32_WINNT=0x0601",
            "-DNDEBUG"
        }
    }
}