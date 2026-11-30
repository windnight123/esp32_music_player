idf_component_register(
    SRCS "audio_buffer.c"
    INCLUDE_DIRS "include"
    REQUIRES freertos heap esp_ringbuf
)