# watch mode faces (clockface.c) and the stopwatch / timer screen (chrono.c), shared by the 85B / 06 firmware and
# the 43C one (firmware-43c)
idf_component_register(SRCS "clockface.c" "chrono.c" INCLUDE_DIRS "include" REQUIRES esp_timer)
