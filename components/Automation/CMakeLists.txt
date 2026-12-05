idf_component_register(
    SRCS "src/automation.cpp" "src/i_button.cpp" "src/i_light_sensor.cpp" "src/i_schedule.cpp" "src/i_motion.cpp" "src/i_sequence.cpp"
    INCLUDE_DIRS "include"
    REQUIRES driver cjson button light_sensor motion_sensor
    PRIV_REQUIRES device
)
