cmake_minimum_required(VERSION 3.16)
project(MuduoEcho LANGUAGES CXX)

set(MUDUO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/muduo")

find_package(Threads REQUIRED)

add_executable(server main.cpp db.cpp llm.cpp mq.cpp ai_strategy.cpp tool_registry.cpp rag_kb.cpp)

set_target_properties(server PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)

target_compile_options(server PRIVATE -Wall -Wextra)

target_include_directories(server PRIVATE "${MUDUO_ROOT}")

target_link_libraries(server PRIVATE
    "${MUDUO_ROOT}/build/lib/libmuduo_net.a"
    "${MUDUO_ROOT}/build/lib/libmuduo_base.a"
    Threads::Threads
)

target_include_directories(server PRIVATE /usr/include/mysql)
target_link_libraries(server PRIVATE mysqlclient)
target_link_libraries(server PRIVATE sodium)

find_package(CURL REQUIRED)
target_link_libraries(server PRIVATE CURL::libcurl)

target_link_libraries(server PRIVATE rabbitmq)

add_executable(chat_worker chat_worker.cpp)
set_target_properties(chat_worker PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)
target_compile_options(chat_worker PRIVATE -Wall -Wextra)
target_include_directories(chat_worker PRIVATE /usr/include/mysql)
target_link_libraries(chat_worker PRIVATE mysqlclient rabbitmq)
add_executable(summary_worker summary_worker.cpp)
set_target_properties(summary_worker PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED YES
    CXX_EXTENSIONS NO
)
target_compile_options(summary_worker PRIVATE -Wall -Wextra)
target_include_directories(summary_worker PRIVATE /usr/include/mysql)
target_link_libraries(summary_worker PRIVATE mysqlclient CURL::libcurl)