-- These two extensions only meet in the command-line tool.
function whale_extensions(link_whale, qjs_defines, engine_common, jit_enabled, tcc_defs, windows)
    local bundled = tcc_defs and (windows or is_plat("linux"))
    for _, name in ipairs({"ts", "aot"}) do
        target("whalejs-" .. name)
            set_kind("static")
            set_default(true)
            add_files("src/whale_" .. name .. ".c")
            add_headerfiles("src/(whale_" .. name .. ".h)")
            add_includedirs("src", {public = true})
            if name == "aot" then
                -- Include the actual objects. A static link dependency would
                -- still require downstream consumers to supply libwhalejs.
                engine_common()
            else
                add_defines(qjs_defines)
            end
        target_end()

        target("whale_" .. name .. "_test")
            set_kind("binary")
            set_rundir("$(projectdir)")
            add_files("tests/" .. name .. "/test_" .. name .. ".c")
            add_deps("whalejs-" .. name)
            if name == "ts" then add_deps("whalejs_static") end
            add_defines(qjs_defines)
            link_whale(false)
        target_end()
    end

    -- Build the compiler as a host tool even on interpreter-only hosts.
    local drivers = {}
    for _, driver in ipairs({
        {"x86_64", "TCC_TARGET_X86_64"},
        {"arm64", "TCC_TARGET_ARM64"},
        {"i386-pe", "TCC_TARGET_I386", "TCC_TARGET_PE"}
    }) do
        local name = "whale-tcc-" .. driver[1]
        table.insert(drivers, name)
        target(name)
            set_kind("binary")
            add_files("src/tcc/whale_tcc_driver.c")
            add_includedirs("src/tcc", "thirdparty/tcc-runtime")
            add_defines(qjs_defines, driver[2])
            if driver[3] then add_defines(driver[3]) end
            link_whale(false)
        target_end()
    end

    if bundled then
        target("whale-link")
            set_kind("binary")
            add_files("src/whale_link.c")
            add_includedirs("src/tcc", "thirdparty/tcc-runtime")
            add_deps("whalejs-aot")
            add_defines(qjs_defines, tcc_defs)
            if not jit_enabled then
                add_files("src/tcc/whale_tcc_iface.c", "src/tcc/lib/libtcc1.c")
                if windows then add_defines("TCC_TARGET_PE") end
            end
            link_whale(false)
        target_end()
        table.insert(drivers, "whale-link")
    end

    target("whalec")
        set_kind("binary")
        set_default(true)
        set_rundir("$(projectdir)")
        add_files("src/whalec.c")
        add_deps("whalejs-ts", "whalejs-aot")
        -- The drivers are separate processes, never linker inputs.
        add_deps(drivers, {inherit = false})
        add_installfiles("tools/whale_ts.cjs", {prefixdir = "bin"})
        after_build(function (target)
            os.cp(path.join(os.projectdir(), "tools", "whale_ts.cjs"), target:targetdir())
        end)
        add_defines(qjs_defines)
        link_whale(false)
    target_end()
end
