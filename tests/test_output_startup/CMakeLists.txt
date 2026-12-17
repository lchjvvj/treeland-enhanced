# SPDX-License-Identifier: Apache-2.0 OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

include("../HeadlessIntegrationTest.cmake")

treeland_add_headless_integration_test(
    NAME test_output_startup
    SOURCES main.cpp
    HEADLESS_OUTPUTS 2
    TIMEOUT 60
)

if(TREELAND_ENABLE_GPU_PROTOCOL_TESTS)
    get_property(env TEST test_output_startup PROPERTY ENVIRONMENT)
    foreach(renderer gles2 vulkan)
        foreach(mode default off)
            set(test test_output_startup_${renderer}_${mode})
            set(damage "WAYLIB_DAMAGE=unset:")
            if(mode STREQUAL "off")
                set(damage "WAYLIB_DAMAGE=set:off")
            endif()
            add_test(NAME ${test} COMMAND test_output_startup)
            set_tests_properties(${test} PROPERTIES
                ENVIRONMENT "${env};OUTPUT_TEST_RENDERER=${renderer}"
                ENVIRONMENT_MODIFICATION "WLR_RENDERER=set:${renderer};${damage};QT_NO_XDG_DESKTOP_PORTAL=set:1"
                FAIL_REGULAR_EXPRESSION "VUID-;SYNC-HAZARD;GL_INVALID"
                LABELS gpu SKIP_RETURN_CODE 77 TIMEOUT 60)
        endforeach()
    endforeach()
endif()
