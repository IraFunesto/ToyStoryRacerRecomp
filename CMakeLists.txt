cmake_minimum_required(VERSION 3.20)
set(PSXRECOMP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/psxrecomp" CACHE PATH
    "Path to psxrecomp")
if(NOT EXISTS "${PSXRECOMP_ROOT}/runtime/runtime.cmake")
    message(FATAL_ERROR
        "PSXRecomp runtime is missing: ${PSXRECOMP_ROOT}/runtime/runtime.cmake\n"
        "This project expects the psxrecomp framework checkout at ${PSXRECOMP_ROOT}.\n"
        "Run: git submodule update --init --recursive\n"
        "If psxrecomp/ is not a submodule, set -DPSXRECOMP_ROOT=<path-to-psxrecomp>.")
endif()

project(ToyStoryRacerRecomp LANGUAGES C CXX)

# --- Opt-in product surfaces (OFF by default in the framework) -------------
# Scaffold prompts / flags fill these. Without recomp-ui, PSX_RECOMP_UI is OFF.
# Setup-host CI requires WIZARD_CMAKE_BLOCK / ENABLE_SETUP_WIZARD (FORCE_SETUP_HOST
# alone does not open first-run / Generate & rebuild).
# recomp-ui submodule present (PSX_RECOMP_UI defaults ON).
# Full netplay UI — enable after adding recomp-ui + testing:
# if(EXISTS "${PSXRECOMP_ROOT}/lib/recomp-net/CMakeLists.txt")
#     set(PSX_NETPLAY ON CACHE BOOL "…" FORCE)
# endif()
set(PSX_SETUP_WIZARD ON CACHE BOOL
    "Advertise first-run setup wizard + Generate & rebuild in recomp-ui" FORCE)
# Fast cycles: the game's generated code counts one cycle per instruction
# (two per load) instead of the R3000A interlock and instruction-cache model.
# The game runs overclocked and paces on VBlank, so exact CPU timing is not
# needed; the count is the same on every PC (online play stays in step).
set(PSX_FAST_CYCLES ON)
include("${PSXRECOMP_ROOT}/runtime/runtime.cmake")

# This project's own mod catalog. The FRAMEWORK stages it -- together with its
# builtin psx.* packages -- into <exe-dir>/mods/bundled, and refuses to
# configure if a catalog exists here but is not declared. Never copy it by
# hand: five titles did, and framework 4cc04be3's rename of the staged
# directory broke all five silently (bead beads-eio.3.101).
set(PSX_PRELOADED_MODS "${CMAKE_CURRENT_SOURCE_DIR}/mods/preloaded")
if(NOT IS_DIRECTORY "${PSX_PRELOADED_MODS}")
    set(PSX_PRELOADED_MODS "NONE")
endif()

psxrecomp_add_game_runtime(psx-runtime
    PRELOADED_MODS_DIR "${PSX_PRELOADED_MODS}"
    # ENABLE_NETPLAY_IF_PRESENT
    # NETPLAY_LOBBY_URL "ws://netplay.retcomm.net:8765"
    ENABLE_SETUP_WIZARD
    WINDOW_TITLE "ToyStoryRacer Recompiled"
    DEFAULT_GAME_CONFIG_PATH "game.toml"
    # players 3-4: their controllers for the online plugin (no multitap: the
    # plugin keeps the game on two ports)
    MAX_PLAYERS 4
    LAUNCHER_BOXART "${CMAKE_CURRENT_SOURCE_DIR}/launcher_assets/img/boxart.tga"
    APP_ICON "${CMAKE_CURRENT_SOURCE_DIR}/assets/psxrecomp.ico"
    GEN_MARKER "generated/SLES_033.98_dispatch.c"
    GEN_FULL_GLOB "generated/SLES_033.98_full_*.c"
    CODEGEN_SETUP_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/codegen_setup.c"
    # Loads come from extracted files (plugins/tsr_disc_files.c): the CD
    # speed-ups are not needed, and Fast Loading would speed the game itself
    # up while the music streams. PGXP has nothing left to correct: the native
    # renderer draws all the 3D, the emulated GPU only the 2D.
    EXCLUDE_BUILTIN_MODS
        psx.enhancement.cd-speed
        psx.enhancement.fast-loading
        psx.enhancement.pgxp
)

# The PGXP variant (-DPSX_PGXP_VARIANT=ON) stages the same mods/bundled as the
# base exe: run its staging only after the base catalog is staged and checked,
# so a parallel build does not wipe the folder under the other target.
function(_tsr_serialize_pgxp_stage)
    if(TARGET psx-runtime-pgxp_mod_catalog_stage AND TARGET psx-runtime_mod_catalog_check)
        add_dependencies(psx-runtime-pgxp_mod_catalog_stage psx-runtime_mod_catalog_check)
    endif()
endfunction()
cmake_language(DEFER CALL _tsr_serialize_pgxp_stage)


# Stage runtime configs next to the exe for direct build/ launches. Only copy
# files that exist — never fail POST_BUILD when game_options.toml is absent.
foreach(_PSX_RUNTIME_CONFIG game.toml game_options.toml)
    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${_PSX_RUNTIME_CONFIG}")
        add_custom_command(TARGET psx-runtime POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${CMAKE_CURRENT_SOURCE_DIR}/${_PSX_RUNTIME_CONFIG}"
                "$<TARGET_FILE_DIR:psx-runtime>/${_PSX_RUNTIME_CONFIG}"
            COMMENT "Staging ${_PSX_RUNTIME_CONFIG}"
            VERBATIM)
    endif()
endforeach()

# Game-owned trusted plugin: selects 21:9 for the toystoryracer.widescreen package.
target_sources(psx-runtime PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/mod_toy_story_racer_widescreen.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_native_scene.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_disc_files.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_memcard.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_quick_start.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_versions.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_settings.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_buttons.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_online.c")
if(WIN32)
    target_link_libraries(psx-runtime PRIVATE ws2_32 iphlpapi)   # tsr_online.c
endif()
if(TARGET psx-runtime-pgxp)
    target_sources(psx-runtime-pgxp PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/plugins/mod_toy_story_racer_widescreen.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_native_scene.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_disc_files.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_memcard.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_quick_start.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_versions.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_settings.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_buttons.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/plugins/tsr_online.c")
    if(WIN32)
        target_link_libraries(psx-runtime-pgxp PRIVATE ws2_32 iphlpapi)
    endif()
endif()

# The launcher's texts follow the game's language (launcher/launcher_i18n.cpp,
# six languages) in place of recomp-ui's one built-in language.
foreach(_tsr_t psx-runtime psx-runtime-pgxp)
    if(TARGET ${_tsr_t})
        get_target_property(_tsr_srcs ${_tsr_t} SOURCES)
        list(FILTER _tsr_srcs EXCLUDE REGEX "common/launcher_i18n\\.cpp$")
        set_property(TARGET ${_tsr_t} PROPERTY SOURCES ${_tsr_srcs})
        target_sources(${_tsr_t} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/launcher/launcher_i18n.cpp")
        target_include_directories(${_tsr_t} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/launcher")
    endif()
endforeach()
