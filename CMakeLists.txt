cmake_minimum_required(VERSION 3.22)
project(Peregon LANGUAGES C CXX)

include(CTest)
option(PEREGON_WITH_QT "Build the Qt Quick panel" ON)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
    add_compile_options(/utf-8)
endif()

add_library(peregon_decoder STATIC core/decoder/frame.c)
target_include_directories(peregon_decoder PUBLIC core/decoder)

add_library(peregon_model STATIC core/model/trip.cpp)
target_include_directories(peregon_model PUBLIC core/model)

add_library(peregon_history STATIC core/history/history_view.cpp)
target_include_directories(peregon_history PUBLIC core/history)
target_link_libraries(peregon_history PUBLIC peregon_model)

add_library(peregon_input STATIC core/input/dispatcher.cpp)
target_include_directories(peregon_input PUBLIC core/input)
target_link_libraries(peregon_input PUBLIC peregon_model)

if(BUILD_TESTING)
    find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)

    add_executable(decoder_test tests/decoder_test.cpp)
    target_link_libraries(decoder_test PRIVATE peregon_decoder)
    add_test(NAME decoder.frame_crc COMMAND decoder_test)

    add_executable(model_test tests/model_test.cpp)
    target_link_libraries(model_test PRIVATE peregon_model)
    add_test(NAME model.startup COMMAND model_test)

    add_executable(trip_events_test tests/trip_events_test.cpp)
    target_link_libraries(trip_events_test PRIVATE peregon_model)
    add_test(NAME model.events COMMAND trip_events_test)

    add_executable(history_view_test tests/history_view_test.cpp)
    target_link_libraries(history_view_test PRIVATE peregon_history)
    add_test(NAME history.view COMMAND history_view_test)

    add_executable(dispatcher_test tests/dispatcher_test.cpp)
    target_link_libraries(dispatcher_test PRIVATE peregon_input)
    add_test(NAME input.dispatcher COMMAND dispatcher_test)

    add_executable(source_fields_test tests/source_fields_test.cpp)
    target_link_libraries(source_fields_test PRIVATE peregon_input)
    add_test(NAME input.fields COMMAND source_fields_test)

    add_test(
        NAME simulator.protocol
        COMMAND ${Python3_EXECUTABLE} -m unittest discover -s tests -p test_simulator.py
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(simulator.protocol PROPERTIES TIMEOUT 30)

    if(PEREGON_WITH_QT)
        add_test(
            NAME simulator.acceptance
            COMMAND ${Python3_EXECUTABLE} -m unittest discover -s tests
                    -p test_simulator_acceptance.py
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
        set_tests_properties(simulator.acceptance PROPERTIES TIMEOUT 210 LABELS integration)
    endif()
endif()

if(PEREGON_WITH_QT)
    find_package(Qt6 6.8.3 EXACT REQUIRED COMPONENTS Core Gui Qml Quick Network Sql)

    add_library(peregon_storage STATIC storage/history_store.cpp storage/history_worker.cpp)
    target_include_directories(peregon_storage PUBLIC storage)
    target_link_libraries(peregon_storage PUBLIC peregon_history Qt6::Core Qt6::Sql)

    add_library(peregon_input_loop STATIC transport/input_loop.cpp)
    target_include_directories(peregon_input_loop PUBLIC transport)
    target_link_libraries(peregon_input_loop PUBLIC peregon_input Qt6::Core)

    add_library(peregon_udp STATIC transport/udp_source.cpp)
    target_include_directories(peregon_udp PUBLIC transport)
    target_link_libraries(peregon_udp PUBLIC peregon_input Qt6::Network PRIVATE peregon_decoder)
    if(WIN32)
        target_link_libraries(peregon_udp PRIVATE ws2_32)
    endif()

    add_library(peregon_http STATIC transport/status_server.cpp transport/status_server.hpp)
    set_target_properties(peregon_http PROPERTIES AUTOMOC ON)
    target_include_directories(peregon_http PUBLIC transport)
    target_link_libraries(peregon_http PUBLIC Qt6::Network)

    add_library(peregon_panel OBJECT app/panel.cpp app/presentation.cpp app/event_card.cpp
        app/history_session.cpp app/history_session.hpp app/panel_run.cpp app/status_json.cpp)
    set_target_properties(peregon_panel PROPERTIES AUTOMOC ON)
    target_include_directories(peregon_panel PUBLIC app)
    target_link_libraries(peregon_panel PUBLIC Qt6::Quick peregon_input_loop peregon_udp peregon_storage peregon_http)
    qt_add_resources(peregon_panel panel PREFIX "/" FILES qml/Main.qml)

    add_executable(peregon app/main.cpp)
    target_link_libraries(peregon PRIVATE peregon_panel)

    if(BUILD_TESTING)
        find_package(Qt6 6.8.3 EXACT REQUIRED COMPONENTS Test)
        add_executable(status_server_test tests/status_server_test.cpp)
        target_link_libraries(status_server_test PRIVATE peregon_http)
        add_test(NAME http.server COMMAND status_server_test)
        set_tests_properties(http.server PROPERTIES TIMEOUT 30)

        add_executable(history_store_test tests/history_store_test.cpp app/event_card.cpp)
        target_include_directories(history_store_test PRIVATE app)
        target_link_libraries(history_store_test PRIVATE peregon_storage)
        add_test(NAME history.store COMMAND history_store_test)

        add_executable(history_worker_test tests/history_worker_test.cpp)
        target_link_libraries(history_worker_test PRIVATE peregon_storage)
        add_test(NAME history.worker COMMAND history_worker_test)
        set_tests_properties(history.store history.worker PROPERTIES TIMEOUT 60)

        # The adapter calls the normal symbol, supplied by a counting wrapper in this test.
        add_library(udp_test_decoder OBJECT core/decoder/frame.c)
        target_include_directories(udp_test_decoder PUBLIC core/decoder)
        target_compile_definitions(udp_test_decoder PRIVATE
            pg_decode_frame=pg_decode_unobserved pg_frame_crc_matches=pg_crc_unobserved)
        add_executable(udp_source_test tests/udp_source_test.cpp)
        target_link_libraries(udp_source_test PRIVATE peregon_udp udp_test_decoder)
        add_test(NAME input.udp COMMAND udp_source_test)

        add_executable(input_loop_test tests/input_loop_test.cpp)
        target_link_libraries(input_loop_test PRIVATE peregon_input_loop peregon_udp)
        add_test(NAME input.loop COMMAND input_loop_test)

        # Stage A uses the same panel without PanelRun's HTTP, storage and UDP wiring.
        add_library(source_panel_fixture OBJECT app/panel.cpp app/event_card.cpp
            app/presentation.cpp app/status_json.cpp)
        target_include_directories(source_panel_fixture PUBLIC app)
        target_link_libraries(source_panel_fixture PUBLIC peregon_input_loop Qt6::Quick)
        qt_add_resources(source_panel_fixture source_panel PREFIX "/" FILES qml/Main.qml)
        foreach(target IN ITEMS source_direct_test source_udp_test)
            add_executable(${target} tests/source_acceptance_test.cpp)
            target_link_libraries(${target} PRIVATE source_panel_fixture Qt6::Test)
        endforeach()
        target_compile_definitions(source_udp_test PRIVATE TEST_UDP)
        target_link_libraries(source_udp_test PRIVATE peregon_udp peregon_http)
        add_test(NAME input.acceptance
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/compare_sources.py
                    $<TARGET_FILE:source_direct_test> $<TARGET_FILE:source_udp_test>)
        set_tests_properties(input.acceptance PROPERTIES TIMEOUT 60
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;QT_SCALE_FACTOR=1")
        set_tests_properties(input.udp input.loop PROPERTIES TIMEOUT 30)

        add_executable(card_test tests/card_test.cpp app/event_card.cpp)
        target_include_directories(card_test PRIVATE app)
        target_link_libraries(card_test PRIVATE peregon_model Qt6::Core)
        add_test(NAME panel.cards COMMAND card_test)

        add_executable(panel_test tests/panel_test.cpp)
        target_link_libraries(panel_test PRIVATE peregon_panel Qt6::Test)
        add_test(NAME panel.startup COMMAND panel_test)
        add_executable(panel_probe tools/panel_probe.cpp tools/display_samples.cpp tools/load_input.cpp)
        target_link_libraries(panel_probe PRIVATE peregon_panel peregon_decoder Qt6::Test)
        add_test(NAME probe.calibration COMMAND panel_probe calibrate)
        add_test(NAME probe.outage COMMAND panel_probe outage-check)
        set_tests_properties(probe.outage PROPERTIES TIMEOUT 45 LABELS integration
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;QT_SCALE_FACTOR=1")

        add_executable(layout_test tests/layout_test.cpp)
        target_link_libraries(layout_test PRIVATE peregon_panel Qt6::Test)
        add_test(NAME panel.layout COMMAND layout_test)
        set_tests_properties(panel.layout probe.calibration PROPERTIES TIMEOUT 120
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;QT_SCALE_FACTOR=1")

        add_executable(frames_acceptance_test tests/frames_acceptance_test.cpp)
        target_link_libraries(frames_acceptance_test PRIVATE source_panel_fixture peregon_udp Qt6::Test)
        add_test(NAME panel.frames COMMAND frames_acceptance_test)
        set_tests_properties(panel.frames PROPERTIES TIMEOUT 90
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;QT_SCALE_FACTOR=1")

        add_executable(services_acceptance_test tests/services_acceptance_test.cpp)
        target_link_libraries(services_acceptance_test PRIVATE peregon_panel Qt6::Test Qt6::Sql)
        add_test(NAME panel.services COMMAND services_acceptance_test)
        set_tests_properties(panel.services PROPERTIES TIMEOUT 120 LABELS integration
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;QT_SCALE_FACTOR=1")

        add_executable(selection_acceptance_test tests/selection_acceptance_test.cpp)
        target_link_libraries(selection_acceptance_test PRIVATE peregon_panel Qt6::Test)
        add_test(NAME panel.selection COMMAND selection_acceptance_test)
        set_tests_properties(panel.selection PROPERTIES TIMEOUT 240 LABELS integration
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;QT_SCALE_FACTOR=1")

        add_executable(panel_history_test tests/panel_history_test.cpp)
        target_link_libraries(panel_history_test PRIVATE peregon_panel Qt6::Test)
        add_test(NAME panel.history COMMAND panel_history_test)

        add_executable(queue_acceptance_test tests/queue_acceptance_test.cpp)
        target_link_libraries(queue_acceptance_test PRIVATE peregon_panel Qt6::Test)
        set_tests_properties(panel.startup PROPERTIES TIMEOUT 30)
        set_tests_properties(panel.history PROPERTIES TIMEOUT 60)
        set_tests_properties(panel.startup panel.history PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software")
        if(WIN32)
            # Qt offscreen on Windows uses FreeType with a separate font directory.
            file(TO_CMAKE_PATH "$ENV{SystemRoot}/Fonts" system_fonts)
            set_property(TEST panel.frames panel.services panel.selection
                input.acceptance panel.startup panel.history panel.layout probe.calibration probe.outage
                APPEND PROPERTY ENVIRONMENT "QT_QPA_FONTDIR=${system_fonts}")
        endif()
    endif()
endif()

option(PEREGON_WITH_GTEST "Build GoogleTest contracts (uses installed GTest or pinned sources)" ON)
if(BUILD_TESTING AND PEREGON_WITH_GTEST)
    find_package(GTest 1.15 CONFIG QUIET)
    if(NOT GTest_FOUND)
        include(FetchContent)
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        set(BUILD_GMOCK OFF CACHE BOOL "" FORCE)
        set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
        FetchContent_Declare(googletest
            URL https://codeload.github.com/google/googletest/tar.gz/refs/tags/v1.15.2
            URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926)
        FetchContent_MakeAvailable(googletest)
    endif()
    include(GoogleTest)
    add_executable(link_quality_test tests/link_quality_test.cpp)
    target_link_libraries(link_quality_test PRIVATE peregon_decoder peregon_model GTest::gtest_main)
    gtest_discover_tests(link_quality_test DISCOVERY_MODE PRE_TEST TEST_PREFIX "quality.")
endif()

if(BUILD_TESTING AND PEREGON_WITH_QT)
    add_executable(quality_panel_test tests/quality_panel_test.cpp)
    target_link_libraries(quality_panel_test PRIVATE peregon_panel Qt6::Test)
    add_test(NAME panel.quality COMMAND quality_panel_test)
    set_tests_properties(panel.quality PROPERTIES TIMEOUT 60
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;QT_SCALE_FACTOR=1")
    set_property(TEST panel.quality APPEND PROPERTY ENVIRONMENT
        "PEREGON_TEST_PYTHON=${Python3_EXECUTABLE}"
        "PEREGON_TEST_EXPORT=${CMAKE_CURRENT_SOURCE_DIR}/tests/quality_export.py")
    if(WIN32)
        set_property(TEST panel.quality APPEND PROPERTY ENVIRONMENT "QT_QPA_FONTDIR=${system_fonts}")
    endif()
endif()

if(BUILD_TESTING)
    foreach(tool IN ITEMS fault_lab soak)
        string(REPLACE "_lab" "" suite "${tool}")
        add_test(NAME ${suite}.validators
            COMMAND ${Python3_EXECUTABLE} -m unittest discover -s tests -p test_${tool}.py
            WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
        set_tests_properties(${suite}.validators PROPERTIES TIMEOUT 30)
    endforeach()
    if(PEREGON_WITH_QT)
        add_test(NAME fault.lab
            COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/fault_lab.py
                --panel $<TARGET_FILE:peregon> --seed 38 --output ${CMAKE_CURRENT_BINARY_DIR}/fault-report)
        set_tests_properties(fault.lab PROPERTIES TIMEOUT 120 LABELS integration
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QT_QUICK_BACKEND=software;QT_SCALE_FACTOR=1")
        if(WIN32)
            set_property(TEST fault.lab APPEND PROPERTY ENVIRONMENT "QT_QPA_FONTDIR=${system_fonts}")
        endif()
    endif()
endif()
