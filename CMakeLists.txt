# CMakeLists.txt for SharedTopicClient

# Add module to include path
target_include_directories(xr PUBLIC ${CMAKE_CURRENT_LIST_DIR})

# Auto-include source files
file(GLOB MODULE_SHAREDTOPICCLIENT_SRC
    "${CMAKE_CURRENT_LIST_DIR}/*.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/*.c"
)

target_sources(xr PRIVATE ${MODULE_SHAREDTOPICCLIENT_SRC})

if(BUILD_TESTING AND NOT CMAKE_CROSSCOMPILING)
    find_package(Threads REQUIRED)
    add_executable(test_shared_topic_client
        "${CMAKE_CURRENT_LIST_DIR}/test/test_shared_topic_client.cpp"
    )
    target_link_libraries(test_shared_topic_client PRIVATE xr Threads::Threads)
    add_test(NAME shared_topic_client COMMAND test_shared_topic_client)
endif()
