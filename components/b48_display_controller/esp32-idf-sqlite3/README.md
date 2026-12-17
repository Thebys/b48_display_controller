# Vendored SQLite for ESP-IDF

- `sqlite3.c`, `include/sqlite3.h`: unmodified SQLite 3.46.0 amalgamation, configured by `config_ext.h`
  (included at the top of `sqlite3.c`).
- `esp32.c`: SQLite VFS on top of ESP-IDF stdio/VFS, derived from
  [siara-cc/esp32-idf-sqlite3](https://github.com/siara-cc/esp32-idf-sqlite3) (LICENSE) with fixes that upstream does
  not have. The header comment of `esp32.c` lists the differences and the durability model.

**Do not replace with upstream:** upstream truncates existing databases when `stat()` fails
(siara-cc/esp32-idf-sqlite3#40, see `BUGS.md` in the repository root).
