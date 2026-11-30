idf_component_register(
    SRCS "mem_pool.c"
    INCLUDE_DIRS "include"
    REQUIRES freertos heap
)