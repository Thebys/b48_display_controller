#include "b48_database_manager.h"

#include "esphome/core/log.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <unistd.h>

namespace esphome {
namespace b48_display_controller {

static const char *const TAG = "b48c.db";

/// SQLite's file header ("SQLite format 3" including the terminating NUL).
static const char SQLITE_MAGIC[16] = "SQLite format 3";
/// Smallest possible database file: one page.
static constexpr long MIN_DATABASE_SIZE = 512;

/// Prepared statement that is finalized when it goes out of scope.
class Statement {
 public:
  Statement(sqlite3 *db, const char *sql) : db_(db) {
    if (sqlite3_prepare_v2(db, sql, -1, &this->stmt_, nullptr) != SQLITE_OK) {
      ESP_LOGE(TAG, "SQL prepare failed: %s", sqlite3_errmsg(db));
      this->stmt_ = nullptr;
    }
  }
  ~Statement() { sqlite3_finalize(this->stmt_); }
  Statement(const Statement &) = delete;
  Statement &operator=(const Statement &) = delete;

  bool ok() const { return this->stmt_ != nullptr; }
  sqlite3_stmt *get() const { return this->stmt_; }
  void bind(int index, int value) { sqlite3_bind_int(this->stmt_, index, value); }
  void bind(int index, const std::string &value) {
    sqlite3_bind_text(this->stmt_, index, value.c_str(), -1, SQLITE_TRANSIENT);
  }
  void bind_int64(int index, int64_t value) { sqlite3_bind_int64(this->stmt_, index, value); }
  void bind_optional(int index, int value) {  // 0 / empty is stored as NULL
    if (value > 0) {
      this->bind(index, value);
    } else {
      sqlite3_bind_null(this->stmt_, index);
    }
  }
  void bind_optional(int index, const std::string &value) {
    if (value.empty()) {
      sqlite3_bind_null(this->stmt_, index);
    } else {
      this->bind(index, value);
    }
  }
  int step() { return sqlite3_step(this->stmt_); }
  /// Runs a statement that returns no rows; logs and returns false on error.
  bool run() {
    if (this->step() == SQLITE_DONE)
      return true;
    ESP_LOGE(TAG, "SQL failed: %s", sqlite3_errmsg(this->db_));
    return false;
  }
  std::string text(int column) const {
    const unsigned char *value = sqlite3_column_text(this->stmt_, column);
    return value != nullptr ? reinterpret_cast<const char *>(value) : "";
  }

 private:
  sqlite3 *db_;
  sqlite3_stmt *stmt_{nullptr};
};

B48DatabaseManager::~B48DatabaseManager() {
  if (this->db_ != nullptr)
    sqlite3_close(this->db_);
}

// ===================================== Opening =====================================

bool B48DatabaseManager::initialize() {
  if (this->db_ != nullptr) {
    sqlite3_close(this->db_);
    this->db_ = nullptr;
  }
  if (sqlite3_initialize() != SQLITE_OK || !this->open_())
    return false;

  // Connection settings (the durability model is described at the top of esp32-idf-sqlite3/esp32.c):
  //  - journal_mode=MEMORY: SQLite's own in-memory rollback journal. LittleFS is copy-on-write and commits a
  //    file atomically on fsync, so the single sync of the database file per transaction is an atomic commit.
  //  - synchronous=EXTRA: sync the database file at every commit.
  //  - locking_mode=EXCLUSIVE: one connection only, no file locking.
  //  - temp_store=MEMORY: temporary tables and statement journals in RAM.
  //  - cache_size=-16: 16 KiB page cache (the compiled-in default is 1 KiB, i.e. two pages).
  //  - page_size=512 only applies to a newly created database.
  static const char *const PRAGMAS[] = {
      "PRAGMA page_size=512;",          "PRAGMA journal_mode=MEMORY;", "PRAGMA synchronous=EXTRA;",
      "PRAGMA locking_mode=EXCLUSIVE;", "PRAGMA temp_store=MEMORY;",   "PRAGMA cache_size=-16;",
  };
  for (const char *pragma : PRAGMAS)
    this->exec_(pragma);
  {
    // Unknown or compiled-out pragmas are silently ignored by SQLite, so check the one durability depends on.
    Statement mode(this->db_, "PRAGMA journal_mode;");
    if (mode.ok() && mode.step() == SQLITE_ROW && mode.text(0) != "memory")
      ESP_LOGW(TAG, "journal_mode is '%s', expected 'memory'", mode.text(0).c_str());
  }

  bool created = false;
  if (!this->create_schema_(created)) {
    sqlite3_close(this->db_);
    this->db_ = nullptr;
    return false;
  }
  if (created)
    this->bootstrap_default_messages_();
  ESP_LOGI(TAG, "Database %s ready", this->database_path_.c_str());
  return true;
}

/**
 * Opens the database file and checks it. The file is deleted only on positive evidence that it is broken: a known
 * size below one page, a header that was read and is not SQLite's, or a failed integrity check. When the file
 * cannot be read, nothing is deleted and opening fails (the caller retries).
 */
bool B48DatabaseManager::open_() {
  const char *path = this->database_path_.c_str();
  bool exists = false;
  FILE *f = fopen(path, "rb");
  if (f != nullptr) {
    exists = true;
    char header[sizeof(SQLITE_MAGIC)] = {0};
    size_t header_read = fread(header, 1, sizeof(header), f);
    long size = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    fclose(f);

    bool broken = false;
    if (size >= 0 && size < MIN_DATABASE_SIZE) {
      ESP_LOGW(TAG, "%s is too small to be a database (%ld bytes)", path, size);
      broken = true;
    } else if (header_read == sizeof(header) && memcmp(header, SQLITE_MAGIC, sizeof(header)) != 0) {
      ESP_LOGW(TAG, "%s is not an SQLite database", path);
      broken = true;
    } else if (header_read != sizeof(header) || size < 0) {
      ESP_LOGE(TAG, "Cannot read %s, keeping it", path);
      return false;
    }
    if (broken) {
      if (!this->quarantine_file_())
        return false;
      exists = false;
    }
  }

  int flags = SQLITE_OPEN_READWRITE | (exists ? 0 : SQLITE_OPEN_CREATE);
  if (sqlite3_open_v2(path, &this->db_, flags, nullptr) != SQLITE_OK) {
    ESP_LOGE(TAG, "Cannot open %s: %s", path, sqlite3_errmsg(this->db_));
    sqlite3_close(this->db_);
    this->db_ = nullptr;
    return false;
  }
  if (!exists)
    return true;

  // Deleted only on positive evidence of corruption: a result other than "ok", SQLITE_CORRUPT or SQLITE_NOTADB.
  // Wiping when the check could not run destroyed the database on every boot while it was compiled out (BUG-002).
  bool corrupted = false;
  {
    Statement check(this->db_, "PRAGMA quick_check(1);");
    int rc = check.ok() ? check.step() : sqlite3_errcode(this->db_);
    if (rc == SQLITE_ROW) {
      corrupted = check.text(0) != "ok";
      if (corrupted)
        ESP_LOGE(TAG, "Integrity check failed: %s", check.text(0).c_str());
    } else if (rc == SQLITE_CORRUPT || rc == SQLITE_NOTADB) {
      corrupted = true;
      ESP_LOGE(TAG, "Database is corrupted (rc=%d)", rc);
    } else {
      ESP_LOGW(TAG, "Integrity check returned no result (rc=%d), keeping the database", rc);
    }
  }
  if (!corrupted)
    return true;

  ESP_LOGW(TAG, "Recreating the corrupted database");
  sqlite3_close(this->db_);
  this->db_ = nullptr;
  if (!this->quarantine_file_())
    return false;
  if (sqlite3_open_v2(path, &this->db_, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) != SQLITE_OK) {
    ESP_LOGE(TAG, "Cannot create %s: %s", path, sqlite3_errmsg(this->db_));
    sqlite3_close(this->db_);
    this->db_ = nullptr;
    return false;
  }
  return true;
}

/// Moves a broken database file aside to <path>.corrupt (replacing an older one) instead of deleting it, so that it
/// can still be inspected or recovered.
bool B48DatabaseManager::quarantine_file_() {
  const std::string corrupt_path = this->database_path_ + ".corrupt";
  unlink(corrupt_path.c_str());
  if (rename(this->database_path_.c_str(), corrupt_path.c_str()) == 0) {
    ESP_LOGW(TAG, "Moved the broken database to %s", corrupt_path.c_str());
    return true;
  }
  if (unlink(this->database_path_.c_str()) == 0) {
    ESP_LOGW(TAG, "Removed the broken database (could not move it, errno %d)", errno);
    return true;
  }
  ESP_LOGE(TAG, "Cannot remove the broken database %s (errno %d)", this->database_path_.c_str(), errno);
  return false;
}

bool B48DatabaseManager::exec_(const char *sql) {
  char *err_msg = nullptr;
  if (sqlite3_exec(this->db_, sql, nullptr, nullptr, &err_msg) == SQLITE_OK)
    return true;
  ESP_LOGW(TAG, "'%s' failed: %s", sql, err_msg ? err_msg : "unknown error");
  sqlite3_free(err_msg);
  return false;
}

bool B48DatabaseManager::create_schema_(bool &created) {
  // The version lives in a table rather than PRAGMA user_version (which once did not seem to persist; the real
  // cause was BUG-001, but existing databases use the table).
  if (!this->exec_("CREATE TABLE IF NOT EXISTS schema_info (key TEXT PRIMARY KEY, value INTEGER);"))
    return false;
  int version = 0;
  {
    Statement query(this->db_, "SELECT value FROM schema_info WHERE key = 'schema_version';");
    int rc = query.ok() ? query.step() : SQLITE_ERROR;
    if (rc == SQLITE_ROW) {
      version = sqlite3_column_int(query.get(), 0);
    } else if (rc != SQLITE_DONE) {
      // Must not be mistaken for a new database (that would add the default messages again)
      ESP_LOGE(TAG, "Cannot read the schema version: %s", sqlite3_errmsg(this->db_));
      return false;
    }
  }
  created = version < 1;
  if (!created)
    return true;

  ESP_LOGI(TAG, "Creating database schema");
  return this->exec_(R"SQL(
    CREATE TABLE IF NOT EXISTS messages (
      message_id INTEGER PRIMARY KEY AUTOINCREMENT,
      priority INTEGER NOT NULL DEFAULT 50,
      is_enabled INTEGER NOT NULL DEFAULT 1,
      tarif_zone INTEGER NOT NULL DEFAULT 0,
      line_number INTEGER NOT NULL DEFAULT 0,
      static_intro TEXT NOT NULL DEFAULT '',
      scrolling_message TEXT NOT NULL,
      next_message_hint TEXT NOT NULL DEFAULT '',
      datetime_added INTEGER NOT NULL,
      duration_seconds INTEGER DEFAULT NULL,
      source_info TEXT DEFAULT NULL
    );
    CREATE INDEX IF NOT EXISTS idx_messages_priority ON messages (is_enabled, priority, message_id);
    CREATE INDEX IF NOT EXISTS idx_messages_expiry ON messages (is_enabled, duration_seconds, datetime_added);
    INSERT OR REPLACE INTO schema_info (key, value) VALUES ('schema_version', 1);
  )SQL");
}

void B48DatabaseManager::bootstrap_default_messages_() {
  // Only for a newly created database: deleting every message must not bring these back after a reboot.
  struct DefaultMessage {
    int priority;
    const char *intro;
    const char *text;
    const char *hint;
  };
  static const DefaultMessage DEFAULTS[] = {
      {40, "Base48", "Podporuj svuj mistni hackerspace! Podporuj Base48.", "Loading"},
      {40, "Base48", "Support your local hackerspace! Support Base48.", "Loading"},
      {36, "Grilovacka", "Grilovacka v Base48 kazdy patek. . . Hackeri a pratele vitani !", "Loading"},
      {36, "Barbecue", "Barbecue at Base48 every Friday. Food, hackers, friends, music, chill.", "Loading"},
      {38, "Uklid", "Udrzujte poradek a cistotu, uklizejte na stolech.", "Cleaning"},
      {38, "Cleanup", "Maintain order and cleanliness, clean the tables.", "Cleaning"},
      {34, "Tech Stack",
       "Running ESPHome on o. g. ESP32. Messages saved in SQLite on LittleFS. Filesystem Partition 512 KB. Exposes "
       "interface to Home Assistant. ASCII messages and DPMB 2005 Firmware.",
       "UART2_TX_OVERF"},
      {34, "Credits",
       "Panel and research - Filip. Serial IBIS protocol research by pavlik.space. Initial HW assistance by Vega "
       "(vega76.cz). ESP - ESPHome - HA software is C++ vibecoded by Thebys. ",
       "GOTO 0xBEEF"},
  };
  ESP_LOGI(TAG, "Adding the default messages to the new database");
  for (const auto &msg : DEFAULTS)
    this->add_persistent_message(msg.priority, 48, 101, msg.intro, msg.text, msg.hint, 0, "SQLiteBootstrap", false);
}

void B48DatabaseManager::wipe_database() {
  ESP_LOGW(TAG, "Deleting %s", this->database_path_.c_str());
  if (this->db_ != nullptr) {
    sqlite3_close(this->db_);
    this->db_ = nullptr;
  }
  if (unlink(this->database_path_.c_str()) != 0)
    ESP_LOGW(TAG, "Cannot delete %s (errno %d)", this->database_path_.c_str(), errno);
  unlink((this->database_path_ + "-journal").c_str());  // Leftover from before journal_mode=MEMORY
}

// ===================================== Messages =====================================

bool B48DatabaseManager::add_persistent_message(int priority, int line_number, int tarif_zone,
                                                const std::string &static_intro, const std::string &scrolling_message,
                                                const std::string &next_message_hint, int duration_seconds,
                                                const std::string &source_info, bool check_duplicates) {
  if (this->db_ == nullptr || scrolling_message.empty())
    return false;

  if (check_duplicates) {
    Statement dup(this->db_, "SELECT COUNT(*) FROM messages WHERE is_enabled = 1 AND scrolling_message = ?;");
    dup.bind(1, scrolling_message);
    if (dup.ok() && dup.step() == SQLITE_ROW && sqlite3_column_int(dup.get(), 0) > 0) {
      ESP_LOGW(TAG, "An active message with the same text exists, not adding a duplicate");
      return false;
    }
  }

  Statement insert(this->db_, R"SQL(
    INSERT INTO messages (is_enabled, priority, line_number, tarif_zone, static_intro, scrolling_message,
                          next_message_hint, datetime_added, duration_seconds, source_info)
    VALUES (1, ?, ?, ?, ?, ?, ?, ?, ?, ?);
  )SQL");
  if (!insert.ok())
    return false;
  insert.bind(1, priority);
  insert.bind(2, line_number);
  insert.bind(3, tarif_zone);
  insert.bind(4, static_intro);
  insert.bind(5, scrolling_message);
  insert.bind(6, next_message_hint);
  insert.bind_int64(7, time(nullptr));
  insert.bind_optional(8, duration_seconds);
  insert.bind_optional(9, source_info);
  if (!insert.run())
    return false;
  ESP_LOGI(TAG, "Added message %lld (priority %d): %.30s", static_cast<long long>(sqlite3_last_insert_rowid(this->db_)),
           priority, scrolling_message.c_str());
  return true;
}

bool B48DatabaseManager::update_persistent_message(int message_id, int priority, bool is_enabled, int line_number,
                                                   int tarif_zone, const std::string &static_intro,
                                                   const std::string &scrolling_message,
                                                   const std::string &next_message_hint, int duration_seconds,
                                                   const std::string &source_info) {
  if (this->db_ == nullptr)
    return false;
  // A changed duration counts from now (the expiry is datetime_added + duration_seconds; SET expressions see the
  // old row). Deleted messages are not touched, so an edit cannot bring one back.
  Statement update(this->db_, R"SQL(
    UPDATE messages SET priority = ?1, is_enabled = ?2, line_number = ?3, tarif_zone = ?4, static_intro = ?5,
                        scrolling_message = ?6, next_message_hint = ?7,
                        datetime_added = CASE WHEN IFNULL(duration_seconds, 0) != IFNULL(?8, 0) THEN ?11
                                              ELSE datetime_added END,
                        duration_seconds = ?8, source_info = ?9
    WHERE message_id = ?10 AND is_enabled = 1;
  )SQL");
  if (!update.ok())
    return false;
  update.bind(1, priority);
  update.bind(2, is_enabled ? 1 : 0);
  update.bind(3, line_number);
  update.bind(4, tarif_zone);
  update.bind(5, static_intro);
  update.bind(6, scrolling_message);
  update.bind(7, next_message_hint);
  update.bind_optional(8, duration_seconds);
  update.bind_optional(9, source_info);
  update.bind(10, message_id);
  update.bind_int64(11, time(nullptr));
  if (!update.run())
    return false;
  if (sqlite3_changes(this->db_) == 0) {
    ESP_LOGW(TAG, "Message %d does not exist or is deleted", message_id);
    return false;
  }
  ESP_LOGI(TAG, "Updated message %d", message_id);
  return true;
}

bool B48DatabaseManager::delete_persistent_message(int message_id) {
  if (this->db_ == nullptr)
    return false;
  Statement disable(this->db_, "UPDATE messages SET is_enabled = 0 WHERE message_id = ? AND is_enabled = 1;");
  if (!disable.ok())
    return false;
  disable.bind(1, message_id);
  if (!disable.run())
    return false;
  if (sqlite3_changes(this->db_) == 0) {
    ESP_LOGW(TAG, "Message %d does not exist or is already deleted", message_id);
    return false;
  }
  ESP_LOGI(TAG, "Deleted message %d", message_id);
  return true;
}

bool B48DatabaseManager::get_active_persistent_messages(std::vector<std::shared_ptr<MessageEntry>> &result) {
  if (this->db_ == nullptr)
    return false;
  std::vector<std::shared_ptr<MessageEntry>> messages;
  Statement query(this->db_, R"SQL(
    SELECT message_id, priority, line_number, tarif_zone, static_intro, scrolling_message, next_message_hint,
           datetime_added, duration_seconds
    FROM messages
    WHERE is_enabled = 1 AND (duration_seconds IS NULL OR duration_seconds = 0 OR datetime_added + duration_seconds > ?)
    ORDER BY priority DESC, message_id ASC;
  )SQL");
  if (!query.ok())
    return false;
  query.bind_int64(1, time(nullptr));
  int rc;
  while ((rc = query.step()) == SQLITE_ROW) {
    sqlite3_stmt *row = query.get();
    auto msg = std::make_shared<MessageEntry>(sqlite3_column_int(row, 0), sqlite3_column_int(row, 2),
                                              sqlite3_column_int(row, 3), query.text(4), query.text(5),
                                              query.text(6), sqlite3_column_int(row, 1), false);
    msg->duration_seconds = sqlite3_column_int(row, 8);  // NULL reads as 0
    if (msg->duration_seconds > 0)
      msg->expiry_time = static_cast<time_t>(sqlite3_column_int64(row, 7)) + msg->duration_seconds;
    messages.push_back(std::move(msg));
  }
  if (rc != SQLITE_DONE) {
    ESP_LOGE(TAG, "Reading messages failed: %s", sqlite3_errmsg(this->db_));
    return false;
  }
  ESP_LOGD(TAG, "Loaded %zu messages", messages.size());
  result = std::move(messages);
  return true;
}

int B48DatabaseManager::expire_old_messages() {
  if (this->db_ == nullptr)
    return -1;
  Statement expire(this->db_, R"SQL(
    UPDATE messages SET is_enabled = 0
    WHERE is_enabled = 1 AND duration_seconds > 0 AND datetime_added + duration_seconds <= ?;
  )SQL");
  if (!expire.ok())
    return -1;
  expire.bind_int64(1, time(nullptr));
  if (!expire.run())
    return -1;
  int expired = sqlite3_changes(this->db_);
  if (expired > 0)
    ESP_LOGI(TAG, "%d messages expired", expired);
  return expired;
}

int B48DatabaseManager::purge_disabled_messages() {
  // Note: VACUUM is not run, the file does not shrink. It used to crash the scheduler when other tasks were running;
  // that was with the old hand-written journal and has not been retested since. Typical databases are < 50 KB.
  if (this->db_ == nullptr || !this->exec_("DELETE FROM messages WHERE is_enabled = 0;"))
    return -1;
  int purged = sqlite3_changes(this->db_);
  ESP_LOGI(TAG, "Purged %d disabled messages", purged);
  return purged;
}

void B48DatabaseManager::dump_all_messages() {
  if (this->db_ == nullptr)
    return;
  Statement query(this->db_, R"SQL(
    SELECT message_id, priority, is_enabled, line_number, tarif_zone, static_intro, scrolling_message,
           next_message_hint, datetime_added, duration_seconds, source_info
    FROM messages ORDER BY message_id;
  )SQL");
  if (!query.ok())
    return;
  ESP_LOGI(TAG, "===== All messages =====");
  int total = 0, enabled = 0;
  while (query.step() == SQLITE_ROW) {
    sqlite3_stmt *row = query.get();
    const bool is_enabled = sqlite3_column_int(row, 2) != 0;
    const time_t added = static_cast<time_t>(sqlite3_column_int64(row, 8));
    const int duration = sqlite3_column_int(row, 9);
    char added_str[20] = "?", expires_str[20] = "never";
    struct tm tm_buf {};
    if (localtime_r(&added, &tm_buf) != nullptr)
      strftime(added_str, sizeof(added_str), "%Y-%m-%d %H:%M:%S", &tm_buf);
    const time_t expires = added + duration;
    if (duration > 0 && localtime_r(&expires, &tm_buf) != nullptr)
      strftime(expires_str, sizeof(expires_str), "%Y-%m-%d %H:%M:%S", &tm_buf);
    ESP_LOGI(TAG, "ID [%d]: %s, Prio=%d, Line=%d, Zone=%d, Added=%s, Expires=%s", sqlite3_column_int(row, 0),
             is_enabled ? "ENABLED" : "disabled", sqlite3_column_int(row, 1), sqlite3_column_int(row, 3),
             sqlite3_column_int(row, 4), added_str, expires_str);
    const std::string text = query.text(6);
    ESP_LOGI(TAG, "  Intro: '%s', Message: '%.30s%s' (len=%zu), Next: '%s', Source: '%s'", query.text(5).c_str(),
             text.c_str(), text.size() > 30 ? "..." : "", text.size(), query.text(7).c_str(),
             query.text(10).c_str());
    total++;
    enabled += is_enabled ? 1 : 0;
  }
  ESP_LOGI(TAG, "===== %d messages (%d enabled) =====", total, enabled);
}

std::string B48DatabaseManager::sanitize_for_database_storage(const std::string &str) {
  // Minimal sanitization - only convert problematic Unicode characters to ASCII
  // Keep Czech characters and emojis intact for later encoding at display time
  std::string result;
  result.reserve(str.length());

  for (size_t i = 0; i < str.length(); ) {
    unsigned char c1 = static_cast<unsigned char>(str[i]);

    if (c1 <= 0x7F) {
      // Standard ASCII - keep as is
      result += c1;
      i++;
    } else if (c1 >= 0xC2 && c1 <= 0xDF && i + 1 < str.length()) {
      // 2-byte UTF-8 sequence - keep as-is (Czech characters etc.)
      unsigned char c2 = static_cast<unsigned char>(str[i + 1]);
      if ((c2 & 0xC0) == 0x80) {
        result += c1;
        result += c2;
        i += 2;
      } else {
        result += c1;
        i++;
      }
    } else if (c1 >= 0xE0 && c1 <= 0xEF && i + 2 < str.length()) {
      // 3-byte UTF-8 sequence - handle specific Unicode punctuation
      unsigned char c2 = static_cast<unsigned char>(str[i + 1]);
      unsigned char c3 = static_cast<unsigned char>(str[i + 2]);
      
      if ((c2 & 0xC0) == 0x80 && (c3 & 0xC0) == 0x80) {
        uint32_t utf8_val = (c1 << 16) | (c2 << 8) | c3;
        
        switch (utf8_val) {
          case 0xE280A6:  // Unicode ellipsis …
            result += "...";
            i += 3;
            break;
          case 0xE2809C:  // Left double quotation mark "
          case 0xE2809D:  // Right double quotation mark "
            result += "\"";
            i += 3;
            break;
          case 0xE28098:  // Left single quotation mark '
          case 0xE28099:  // Right single quotation mark '
            result += "'";
            i += 3;
            break;
          case 0xE28093:  // En dash –
          case 0xE28094:  // Em dash —
            result += "-";
            i += 3;
            break;
          default:
            // Keep all other 3-byte sequences (including emojis) as-is
            result += c1;
            result += c2;
            result += c3;
            i += 3;
            break;
        }
      } else {
        result += c1;
        i++;
      }
    } else {
      // 4-byte UTF-8 or invalid - keep as-is (includes most emojis)
      result += c1;
      i++;
    }
  }
  
  return result;
}

}  // namespace b48_display_controller
}  // namespace esphome
