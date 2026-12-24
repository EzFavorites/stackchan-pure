idf_component_register(
    SRCS "tracker_luma.c" "tracker_track.c" "tracker_cascade.c"
        "tracker_cascade_data.c" "tracker_latch.c" "tracker_engage.c"
    INCLUDE_DIRS "include"
    REQUIRES log
)
