# AnimatedGIF 2.2.0 (bitluni/Arduino lib), vendored from
# ~/Arduino/libraries/AnimatedGIF/src with 3 one-line patches:
# ESP_PLATFORM added to the portable (non-Arduino) include guard in
# AnimatedGIF.h and to the two millis()/delay() pacing guards in
# AnimatedGIF.cpp — frame pacing is done by gif_task instead.
idf_component_register(SRCS "AnimatedGIF.cpp"
                       INCLUDE_DIRS "include")