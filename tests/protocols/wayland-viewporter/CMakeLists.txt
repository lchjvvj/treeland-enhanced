# SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only
treeland_add_protocol_test(
    NAME wayland_viewporter
    XML "${WAYLAND_PROTOCOLS_DATADIR}/stable/viewporter/viewporter.xml"
    SETUP "${CMAKE_CURRENT_SOURCE_DIR}/setup.cpp"
    CLIENT "${CMAKE_CURRENT_SOURCE_DIR}/wayland-viewporter.c"
)

if(TREELAND_ENABLE_GPU_PROTOCOL_TESTS AND CMAKE_BUILD_TYPE STREQUAL "Debug")
    get_property(env TEST test_wayland_viewporter PROPERTY ENVIRONMENT)
    foreach(renderer vulkan gles2)
        set(test test_wayland_viewporter_${renderer}_import)
        add_test(NAME ${test} COMMAND test_wayland_viewporter)
        set_tests_properties(${test} PROPERTIES
            ENVIRONMENT "${env};VIEWPORTER_TEST_RENDERER=${renderer};WAYLIB_DAMAGE_FAIL=client-import:1"
            ENVIRONMENT_MODIFICATION "WLR_RENDERER=set:${renderer};WAYLIB_DAMAGE=unset:;QT_NO_XDG_DESKTOP_PORTAL=set:1"
            FAIL_REGULAR_EXPRESSION "VUID-;SYNC-HAZARD;GL_INVALID"
            LABELS "protocols;gpu" SKIP_REGULAR_EXPRESSION "SKIP   :"
            SKIP_RETURN_CODE 77 TIMEOUT 30)
    endforeach()
endif()
