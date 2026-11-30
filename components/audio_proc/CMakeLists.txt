idf_component_register(
    SRCS "pcm_convert.c" "resampler.c" "container_prefix.c"
    INCLUDE_DIRS "include"
    REQUIRES esp_common
)
