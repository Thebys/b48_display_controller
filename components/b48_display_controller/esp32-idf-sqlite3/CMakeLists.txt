# Vendored SQLite 3.46.0 amalgamation + ESP-IDF VFS (esp32.c). Compile-time options: config_ext.h.
idf_component_register(SRCS "sqlite3.c" "esp32.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_hw_support esp_rom)

# NDEBUG compiles SQLite's assert() out; the -Wno flags silence warnings of the unmodified amalgamation.
target_compile_options(${COMPONENT_LIB} PRIVATE
                       -DNDEBUG
                       -Wno-unused-value -Wno-unused-label -Wno-unused-function -Wno-unused-but-set-variable
                       -Wno-unused-variable -Wno-maybe-uninitialized -Wno-unused-parameter -Wno-sign-compare
                       -Wno-old-style-declaration)
