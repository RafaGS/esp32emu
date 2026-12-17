# The AMD Am7990 LANCE (include/am7990.h): the Ethernet controller of
# esp32sun's SPARCstation 1 and of the Riebl VME LAN card in esp32ste's TT
# (sdltt); platform independent
idf_component_register(SRCS "am7990.c"
                       INCLUDE_DIRS "include")
target_compile_options(${COMPONENT_LIB} PRIVATE -O2)
