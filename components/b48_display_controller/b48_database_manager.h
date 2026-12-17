#pragma once

#include <ctime>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <sqlite3.h>

namespace esphome {
namespace b48_display_controller {

/// One message, as cached in RAM. Ephemeral messages are never stored in the database (message_id -1).
struct MessageEntry {
  bool is_ephemeral = false;
  int message_id = -1;
  int priority = 50;             // 0-100
  time_t expiry_time = 0;        // 0 = never
  time_t last_display_time = 0;  // Ephemeral messages only (persistent ones are tracked by the controller)
  int duration_seconds = 0;      // Persistent messages: lifetime counted from when they were added, 0 = permanent
  int line_number = 0;           // IBIS line number (l command)
  int tarif_zone = 0;            // IBIS tariff zone (e command)
  std::string static_intro;       // Destination text (zI command)
  std::string scrolling_message;  // Scrolling text (zM command)
  std::string next_message_hint;  // Next stop text (v command)

  MessageEntry() = default;
  MessageEntry(int message_id, int line_number, int tarif_zone, const std::string &static_intro,
               const std::string &scrolling_message, const std::string &next_message_hint, int priority = 50,
               bool is_ephemeral = false)
      : is_ephemeral(is_ephemeral),
        message_id(message_id),
        priority(priority),
        line_number(line_number),
        tarif_zone(tarif_zone),
        static_intro(static_intro),
        scrolling_message(scrolling_message),
        next_message_hint(next_message_hint) {}
};

/**
 * Message storage in SQLite. Messages are disabled rather than deleted (fewer flash writes); disabled ones are
 * removed by purge_disabled_messages(). Not thread-safe: use from the main loop only (SQLITE_THREADSAFE=0).
 */
class B48DatabaseManager {
 public:
  explicit B48DatabaseManager(std::string db_path) : database_path_(std::move(db_path)) {}
  ~B48DatabaseManager();
  B48DatabaseManager(const B48DatabaseManager &) = delete;
  B48DatabaseManager &operator=(const B48DatabaseManager &) = delete;

  /// Opens (or creates) the database, checks its integrity and creates the schema. A newly created database gets
  /// the default messages. The file is only deleted on positive evidence that it is not a valid database.
  bool initialize();
  /// Closes and deletes the database file; call initialize() afterwards.
  void wipe_database();

  bool add_persistent_message(int priority, int line_number, int tarif_zone, const std::string &static_intro,
                              const std::string &scrolling_message, const std::string &next_message_hint,
                              int duration_seconds, const std::string &source_info, bool check_duplicates = true);
  /// Returns false when the message does not exist or is deleted. A changed duration counts from now.
  bool update_persistent_message(int message_id, int priority, bool is_enabled, int line_number, int tarif_zone,
                                 const std::string &static_intro, const std::string &scrolling_message,
                                 const std::string &next_message_hint, int duration_seconds,
                                 const std::string &source_info);
  /// Disables the message; returns false when it does not exist.
  bool delete_persistent_message(int message_id);

  /// Enabled, not yet expired messages, highest priority first. Returns false (and leaves `messages` unchanged)
  /// when reading fails.
  bool get_active_persistent_messages(std::vector<std::shared_ptr<MessageEntry>> &messages);
  /// Disables expired messages; returns their number, or -1 on error.
  int expire_old_messages();
  /// Deletes disabled messages; returns their number, or -1 on error.
  int purge_disabled_messages();
  /// Logs every message, including disabled ones.
  void dump_all_messages();

  /// Replaces typographic punctuation (quotes, dashes, ellipsis) with ASCII; keeps all other UTF-8 as is.
  static std::string sanitize_for_database_storage(const std::string &str);

 protected:
  bool open_();
  bool quarantine_file_();
  bool exec_(const char *sql);
  bool create_schema_(bool &created);
  void bootstrap_default_messages_();

  std::string database_path_;
  sqlite3 *db_{nullptr};
};

}  // namespace b48_display_controller
}  // namespace esphome
