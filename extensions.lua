-- These two extensions only meet in the command-line tool.
function whale_extensions(link_whale, qjs_defines, engine_common, jit_enabled, tcc_defs, windows)
    local bundled = tcc_defs and (windows or is_plat("linux"))
    if bundled then
        target("whale-aot-runtime")
            set_kind("binary")
            set_policy("build.fence", true)
            add_files("src/whale_template.c", "src/whale_aot.c")
            engine_common(true)
            link_whale(false)
            after_build(function (target)
                local header = path.join(target:targetdir(), "generated", "whale_runtime.inc")
                os.execv(is_host("windows") and "python" or "python3",
                         {"tools/embed_runtime.py", target:targetfile(), header})
            end)
        target_end()
    end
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
                add_defines("WHALE_AOT_ENABLED")
                add_files("src/whale_image.c", "src/tcc/whale_tcc_x86_64.c",
                          "src/tcc/whale_tcc_arm64.c", "src/tcc/whale_tcc_i386_pe.c")
                if bundled then
                    add_files("src/tcc/whale_tcc_aot.c")
                    add_defines("WHALE_BUNDLED", tcc_defs)
                    add_deps("whale-aot-runtime", {inherit = false})
                    add_includedirs("$(builddir)/$(plat)/$(arch)/$(mode)/generated")
                end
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
            if name == "aot" and bundled then add_defines("WHALE_BUNDLED") end
            add_defines(qjs_defines)
            link_whale(false)
        target_end()
    end

    if jit_enabled then
        target("whale_tcc_test")
            set_kind("binary")
            add_files("tests/aot/test_tcc.c")
            add_includedirs("src", "src/tcc", "thirdparty/tcc-runtime")
            add_defines(qjs_defines, tcc_defs)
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
        target("whale_tcc_boundary_test")
            set_kind("binary")
            add_files("tests/aot/test_tcc_boundary.c")
            add_deps("whalejs-aot")
            add_defines(qjs_defines)
            link_whale(false)
        target_end()
        target("whale-link")
            set_kind("binary")
            add_files("src/whale_link.c")
            add_deps("whalejs-aot")
            add_defines(qjs_defines)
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
        -- Preserve the standalone tools for SDK users. whalec itself calls
        -- the in-process API, even for foreign objects.
        add_deps(drivers, {inherit = false})
        add_installfiles("tools/whale_ts.cjs", {prefixdir = "bin"})
        after_build(function (target)
            os.cp(path.join(os.projectdir(), "tools", "whale_ts.cjs"), target:targetdir())
        end)
        add_defines(qjs_defines)
        link_whale(false)
    target_end()
end
