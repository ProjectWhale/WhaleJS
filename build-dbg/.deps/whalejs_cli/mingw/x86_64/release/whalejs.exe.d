{
    values = {
        [[C:\Program Files\mingw64\bin\x86_64-w64-mingw32-g++]],
        {
            "-m64",
            [[-Lbuild-dbg\mingw\x86_64\release]],
            "-s",
            "-lwhalejs",
            "-lpthread",
            "-static",
            "-static-libgcc",
            "-Wl,--stack,8388608",
            "-Wl,--export-all-symbols"
        }
    },
    files = {
        [[build-dbg\.objs\whalejs_cli\mingw\x86_64\release\src\gen\repl.c.obj]],
        [[build-dbg\.objs\whalejs_cli\mingw\x86_64\release\src\gen\standalone.c.obj]],
        [[build-dbg\.objs\whalejs_cli\mingw\x86_64\release\src\qjs.c.obj]],
        [[build-dbg\mingw\x86_64\release\libwhalejs.a]]
    }
}