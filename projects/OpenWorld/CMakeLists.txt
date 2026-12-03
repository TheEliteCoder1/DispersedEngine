cmake_minimum_required(VERSION 3.20)

set(PROJECT_SOURCES
    scripts/game.cpp
    scripts/losing_screen.cpp
    scripts/main_menu.cpp
    scripts/battle.cpp
)

add_executable(OpenWorld ${PROJECT_SOURCES})

target_compile_definitions(OpenWorld PRIVATE PROJECT_SCRIPT_BUILD=1 LOSING_SCREEN_STANDALONE=1 MAIN_MENU_STANDALONE=1)

target_link_libraries(OpenWorld PRIVATE DispersedEngine)

target_include_directories(OpenWorld PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/scripts
)

add_custom_command(TARGET OpenWorld POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory
        ${CMAKE_CURRENT_SOURCE_DIR}
        $<TARGET_FILE_DIR:OpenWorld>/OpenWorld
    COMMENT "Copying entire OpenWorld folder next to executable"
)

if(EMSCRIPTEN)
    set_target_properties(OpenWorld PROPERTIES SUFFIX ".html")

    # NOTE: -fexceptions / EXCEPTION_CATCHING_ALLOWED=all were removed for
    # the web build. Under Emscripten, enabling exceptions everywhere
    # instruments every function that could throw so it can maintain a
    # try-state, and `throw` is implemented on top of JS exceptions —
    # both are far more expensive than native. None of the game code's
    # try/catch sites (ComponentResourceManager::load*, WorldBinary::load,
    # change_scene, AnimationFrameEditor::load/saveResource) run in a hot
    # path, so the instrumentation cost was being paid for no benefit.
    # If you later need real C++ exceptions on web, add back only
    # "-fexceptions" and drop the EXCEPTION_CATCHING_ALLOWED flag so the
    # fast path stays enabled.
    target_compile_options(OpenWorld PRIVATE -O3)
    target_link_options(OpenWorld PRIVATE
        -O3
        -sALLOW_MEMORY_GROWTH=1
        -sINITIAL_MEMORY=256MB
        -sUSE_WEBGL2=1
        -sFORCE_FILESYSTEM
        "--preload-file=${CMAKE_CURRENT_SOURCE_DIR}@/OpenWorld"
        "--shell-file=${CMAKE_SOURCE_DIR}/minimal_shell.html"
    )
endif()