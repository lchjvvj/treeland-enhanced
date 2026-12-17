find_package(Qt6 REQUIRED COMPONENTS Gui Test)
add_executable(test_scene_damage main.cpp)
target_link_libraries(test_scene_damage PRIVATE Waylib::WaylibServer Qt::Gui Qt::Test)
add_test(NAME test_scene_damage COMMAND test_scene_damage)
set_property(TEST test_scene_damage PROPERTY TIMEOUT 30)

if(TREELAND_ENABLE_GPU_PROTOCOL_TESTS)
    find_package(Qt6 REQUIRED COMPONENTS Qml Quick)
    add_executable(test_scene_damage_gpu gpu.cpp)
    target_link_libraries(test_scene_damage_gpu PRIVATE
        Waylib::WaylibServer Qt::Gui Qt::Qml Qt::Quick Qt::Test)
    foreach(backend gles2 vulkan)
        add_test(NAME test_scene_damage_${backend} COMMAND test_scene_damage_gpu)
        set_tests_properties(test_scene_damage_${backend} PROPERTIES
            ENVIRONMENT "WLR_BACKENDS=headless;WLR_HEADLESS_OUTPUTS=3;WLR_RENDERER=${backend};WAYLIB_DAMAGE=verify"
            TIMEOUT 90 LABELS gpu SKIP_RETURN_CODE 77)
        add_test(NAME test_scene_damage_${backend}_modeset COMMAND test_scene_damage_gpu)
        set_tests_properties(test_scene_damage_${backend}_modeset PROPERTIES
            ENVIRONMENT "WLR_BACKENDS=headless;WLR_HEADLESS_OUTPUTS=1;WLR_RENDERER=${backend};WAYLIB_TEST_MODESET=1"
            ENVIRONMENT_MODIFICATION "WAYLIB_DAMAGE=unset:"
            TIMEOUT 30 LABELS gpu SKIP_RETURN_CODE 77)
        if(CMAKE_BUILD_TYPE STREQUAL "Debug")
            # The initial four commits are modesets. The first ordinary
            # commit is A's second frame.
            foreach(failure begin:2 commit:1 verify:5 acquire:6 prepare:5 release:5 submit:2 upload:5 clear:1 draw:1)
                string(REGEX REPLACE ":.*" "" stage "${failure}")
                set(outputs 4)
                if(stage MATCHES "^(clear|draw)$")
                    # Exercise replacement on the first reusable primary.
                    set(outputs 1)
                endif()
                set(test "test_scene_damage_${backend}_${stage}")
                add_test(NAME ${test} COMMAND test_scene_damage_gpu)
                set_tests_properties(${test} PROPERTIES
                    ENVIRONMENT "WLR_BACKENDS=headless;WLR_HEADLESS_OUTPUTS=${outputs};WLR_RENDERER=${backend};WAYLIB_DAMAGE=verify;WAYLIB_DAMAGE_FAIL=${failure}"
                    TIMEOUT 30 LABELS gpu SKIP_RETURN_CODE 77)
            endforeach()
        endif()
    endforeach()
    # Exercise the process default even when a developer exports a fallback.
    # These tests require partial draws and compare them to full redraws.
    add_test(NAME test_scene_damage_gles2_backdrop COMMAND test_scene_damage_gpu)
    set_tests_properties(test_scene_damage_gles2_backdrop PROPERTIES
        ENVIRONMENT "WLR_BACKENDS=headless;WLR_HEADLESS_OUTPUTS=2;WLR_RENDERER=gles2"
        ENVIRONMENT_MODIFICATION "WAYLIB_DAMAGE=unset:"
        TIMEOUT 90 LABELS gpu SKIP_RETURN_CODE 77)
    foreach(direct 0 1)
        add_test(NAME test_scene_damage_backdrop_${direct} COMMAND test_scene_damage_gpu)
        set_tests_properties(test_scene_damage_backdrop_${direct} PROPERTIES
            ENVIRONMENT "WLR_BACKENDS=headless;WLR_HEADLESS_OUTPUTS=2;WLR_RENDERER=vulkan;WAYLIB_VULKAN_DIRECT_BACKDROP=${direct}"
            ENVIRONMENT_MODIFICATION "WAYLIB_DAMAGE=unset:"
            TIMEOUT 90 LABELS gpu SKIP_RETURN_CODE 77)
    endforeach()
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        # After four initial output images, A imports its new layer, the
        # uncomposited base and finally the shadow image sampled by B.
        set(imports 4)
        foreach(source layer base mirror)
            math(EXPR imports "${imports} + 1")
            set(test "test_scene_damage_gles2_import_${source}")
            add_test(NAME ${test} COMMAND test_scene_damage_gpu)
            set_tests_properties(${test} PROPERTIES
                ENVIRONMENT "WLR_BACKENDS=headless;WLR_HEADLESS_OUTPUTS=4;WLR_RENDERER=gles2;WAYLIB_DAMAGE=verify;WAYLIB_DAMAGE_FAIL=gles-import:${imports}"
                TIMEOUT 30 LABELS gpu SKIP_RETURN_CODE 77)
        endforeach()
        function(add_backdrop_failure backend prefix failure)
            string(REGEX REPLACE ":.*" "" stage "${failure}")
            set(test "test_scene_damage_${prefix}backdrop_recovery_${stage}")
            add_test(NAME ${test} COMMAND test_scene_damage_gpu)
            set_tests_properties(${test} PROPERTIES
                ENVIRONMENT "WLR_BACKENDS=headless;WLR_HEADLESS_OUTPUTS=2;WLR_RENDERER=${backend};WAYLIB_DAMAGE=on;WAYLIB_DAMAGE_FAIL=${failure}"
                TIMEOUT 90 LABELS gpu SKIP_RETURN_CODE 77)
            if(stage STREQUAL "inline-stencil")
                add_test(NAME ${test}_untracked COMMAND test_scene_damage_gpu)
                get_property(env TEST ${test} PROPERTY ENVIRONMENT)
                set_tests_properties(${test}_untracked PROPERTIES
                    ENVIRONMENT "${env};WAYLIB_TEST_CLEAR_CLIPS=1"
                    TIMEOUT 90 LABELS gpu SKIP_RETURN_CODE 77)
            endif()
        endfunction()
        foreach(failure backdrop-prepare:10 backdrop:10 inline-stencil:1 stencil-clear:1)
            add_backdrop_failure(vulkan "" ${failure})
        endforeach()
        foreach(failure gles-backdrop-prepare:10 gles-backdrop:10 inline-stencil:1 stencil-clear:1)
            add_backdrop_failure(gles2 "gles2_" ${failure})
        endforeach()
    endif()
    # wlroots writes validation messages to stderr even when the Qt test
    # exits successfully. Only apply this to native Vulkan (not GL on Zink).
    get_property(damage_tests DIRECTORY PROPERTY TESTS)
    list(FILTER damage_tests INCLUDE REGEX "^test_scene_damage_(vulkan|backdrop)")
    set_tests_properties(${damage_tests} PROPERTIES FAIL_REGULAR_EXPRESSION "VUID-;SYNC-HAZARD")
endif()
