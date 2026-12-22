idf_component_register(SRCS "main.c" REQUIRES ulp)

ulp_add_project("ulp_watchdog" "${CMAKE_CURRENT_LIST_DIR}/../ulp/")
