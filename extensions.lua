-- These two extensions only meet in the command-line tool.
function whale_extensions(link_whale, qjs_defines, jit_enabled)
    for _, name in ipairs({"ts", "aot"}) do
        target("whalejs-" .. name)
            set_kind("static")
            add_files("src/whale_" .. name .. ".c")
            add_includedirs("src", {public = true})
            add_defines(qjs_defines)
        target_end()

        target("whale_" .. name .. "_test")
            set_kind("binary")
            set_rundir("$(projectdir)")
            add_files("tests/" .. name .. "/test_" .. name .. ".c")
            add_deps("whalejs-" .. name, "whalejs_static")
            add_defines(qjs_defines)
            link_whale(false)
        target_end()
    end

    -- Build the compiler as a host tool even on interpreter-only hosts.
    for _, driver in ipairs({
        {"x86_64", "TCC_TARGET_X86_64"},
        {"arm64", "TCC_TARGET_ARM64"},
        {"i386-pe", "TCC_TARGET_I386", "TCC_TARGET_PE"}
    }) do
        target("whale-tcc-" .. driver[1])
            set_kind("binary")
            add_files("src/tcc/whale_tcc_driver.c")
            add_includedirs("src/tcc", "thirdparty/tcc-runtime")
            add_defines(qjs_defines, driver[2])
            if driver[3] then add_defines(driver[3]) end
            link_whale(false)
        target_end()
    end

    target("whalec")
        set_kind("binary")
        set_rundir("$(projectdir)")
        add_files("src/whalec.c")
        add_deps("whalejs-ts", "whalejs-aot", "whalejs_static")
        add_defines(qjs_defines)
        link_whale(false)
    target_end()
end
