
treeland_add_protocol_test(
    NAME treeland_capture_desktop_v1
    XML "${TREELAND_PROTOCOLS_DATA_DIR}/treeland-capture-unstable-v1.xml"
    SETUP "${CMAKE_CURRENT_SOURCE_DIR}/setup.cpp"
    CLIENT "${CMAKE_CURRENT_SOURCE_DIR}/treeland-capture-desktop-v1.c"
)

# CaptureManagerV1 and the production CaptureSourceSelector are supplied by
# the Treeland.Capture module, which libtreeland keeps private.
target_link_libraries(test_treeland_capture_desktop_v1 PRIVATE capture)
target_compile_definitions(test_treeland_capture_desktop_v1 PRIVATE WLR_USE_UNSTABLE)

get_property(env TEST test_treeland_capture_desktop_v1 PROPERTY ENVIRONMENT)
add_test(NAME test_treeland_capture_desktop_v1_short_buffer COMMAND test_treeland_capture_desktop_v1)
set_tests_properties(test_treeland_capture_desktop_v1_short_buffer PROPERTIES
    ENVIRONMENT "${env};CAPTURE_TEST_SHORT_BUFFER=1"
    ENVIRONMENT_MODIFICATION "QT_NO_XDG_DESKTOP_PORTAL=set:1"
    LABELS protocols TIMEOUT 30)
