add_library(wsm-services STATIC
    src/services.cpp
    src/pro_audio_engine.cpp
)

target_include_directories(wsm-services PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(wsm-services PUBLIC
    wsm-proto
    ole32
    user32
    avrt
)
