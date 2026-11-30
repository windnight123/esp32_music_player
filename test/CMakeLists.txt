cmake_minimum_required(VERSION 3.16)

# 音频缓冲组件测试工程：组件目录 + 只编译被测组件及其测试
set(EXTRA_COMPONENT_DIRS "../components")
set(TEST_COMPONENTS "audio_buffer;mem_pool;audio_proc" CACHE STRING "Components to test")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
idf_build_set_property(MINIMAL_BUILD ON)
project(esp32_music_player_tests)