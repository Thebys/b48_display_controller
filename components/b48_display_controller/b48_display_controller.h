#pragma once

#include "esphome/core/component.h"
#include "esphome/core/gpio.h"
#include "esphome/components/api/custom_api_device.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/uart/uart.h"

#include <atomic>
#include <ctime>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "b48_database_manager.h"
#include "buse120_serial_protocol.h"

namespace esphome {
namespace b48_display_controller {

/// Messages with 0 < duration < this many seconds are ephemeral (kept in RAM only); all others are stored.
static constexpr int EPHEMERAL_DURATION_THRESHOLD_SECONDS = 3600;

/**
 * Drives a BUSE120 (IBIS) tram display: keeps the messages (persistent ones in SQLite on LittleFS, ephemeral ones in
 * RAM), picks the next one to show and sends it over the UART. Also registers the Home Assistant actions.
 *
 * Display loop: TRANSITION (display cycle 6, the texts of the next message are sent) -> DISPLAY (cycle 0 scrolls
 * the message for a length-based time) -> TRANSITION ... An emergency message (ephemeral, priority >= threshold)
 * interrupts the loop immediately.
 *
 * Threading: everything runs in the main loop, except the web handler (httpd task), which only uses the thread-safe
 * interface marked below. The database (SQLITE_THREADSAFE=0) is only ever touched from the main loop; message_mutex_
 * guards the persistent message cache and the web operation queue.
 */
class B48DisplayController : public Component, public api::CustomAPIDevice {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;
  void on_shutdown() override;
  float get_setup_priority() const override { return setup_priority::LATE; }

  // --- Configuration (code generation) ---
  void set_uart(uart::UARTComponent *uart) { this->serial_protocol_.set_uart(uart); }
  void set_database_path(const std::string &path) { this->database_path_ = path; }
  void set_transition_duration(int seconds) { this->transition_duration_s_ = seconds; }
  void set_time_sync_interval(int seconds) { this->time_sync_interval_s_ = seconds; }
  void set_emergency_priority_threshold(int threshold) { this->emergency_priority_threshold_ = threshold; }
  void set_wipe_database_on_boot(bool wipe) { this->wipe_database_on_boot_ = wipe; }
  /// Test boards only: GPIO pulled high at boot to power the display.
  void set_display_enable_pin(InternalGPIOPin *pin) { this->display_enable_pin_ = pin; }
  void set_purge_interval_hours(int hours) { this->purge_interval_hours_ = hours; }
  void set_message_queue_size_sensor(sensor::Sensor *sensor) { this->message_queue_size_sensor_ = sensor; }

  // --- Message management (main loop: YAML lambdas, Home Assistant actions) ---

  /**
   * Adds a message. duration_seconds <= 0: permanent; 0 < duration < EPHEMERAL_DURATION_THRESHOLD_SECONDS: ephemeral
   * (RAM only, shown until it expires); longer: stored with an expiry. Without a database every message is ephemeral.
   * check_duplicates rejects a stored message whose scrolling text equals an active one.
   */
  bool add_message(int priority, int line_number, int tarif_zone, const std::string &static_intro,
                   const std::string &scrolling_message, const std::string &next_message_hint, int duration_seconds,
                   const std::string &source_info = "", bool check_duplicates = true);
  bool update_message(int message_id, int priority, bool is_enabled, int line_number, int tarif_zone,
                      const std::string &static_intro, const std::string &scrolling_message,
                      const std::string &next_message_hint, int duration_seconds = 0,
                      const std::string &source_info = "");
  /// Disables a stored message; disabled messages are physically removed by the periodic purge.
  bool delete_persistent_message(int message_id);
  bool wipe_and_reinitialize_database();
  bool purge_disabled_messages();
  /// Formats the LittleFS partition (all messages are lost) and reboots. Recovery for a filesystem that cannot be
  /// mounted: that is no longer formatted automatically when the partition still contains a filesystem.
  void format_storage();
  void dump_database_for_diagnostics();
  void display_filesystem_stats() { this->log_filesystem_stats_(); }

  // --- Manual display control (Home Assistant actions) ---
  /// Sends a raw IBIS command (\xHH escapes allowed); only while the state machine is paused.
  void send_raw_buse_command(const std::string &raw_payload);
  void pause_state_machine();
  void resume_state_machine();
  bool is_state_machine_paused() const { return this->state_machine_paused_.load(); }

  // --- Thread-safe interface (also used by the web handler from the httpd task) ---

  /// Reloads the message cache from the database in the main loop.
  void trigger_cache_refresh() { this->pending_message_cache_refresh_.store(true); }

  /// A message modification requested by the web UI, executed later in the main loop.
  struct WebOperation {
    enum Type { CREATE, UPDATE, DELETE } type{CREATE};
    int message_id{0};
    int priority{50};
    int line_number{0};
    int tarif_zone{0};
    int duration_seconds{0};
    std::string static_intro;
    std::string scrolling_message;
    std::string next_message_hint;
  };
  static constexpr size_t MAX_PENDING_WEB_OPERATIONS = 8;
  /// Returns false when the queue is full (the request should be retried later).
  bool enqueue_web_operation(WebOperation op);
  /// Copy of the active persistent messages as last loaded from the database.
  std::vector<std::shared_ptr<MessageEntry>> get_persistent_messages_snapshot();
  /// Reboots the device from the main loop (after the HTTP response has been sent).
  void request_restart() { this->restart_requested_.store(true); }

 protected:
  enum class State { TRANSITION, DISPLAY };

  // Setup
  void register_actions_();
  bool initialize_filesystem_();
  bool initialize_database_();
  void log_filesystem_stats_();

  // Main loop steps
  void process_pending_web_operations_();
  bool refresh_message_cache_();
  void run_maintenance_();
  void sync_display_time_();
  void enter_state_(State state);
  void run_transition_();
  void run_display_();

  // Message selection and output
  std::shared_ptr<MessageEntry> select_next_message_();
  time_t last_shown_time_(const MessageEntry &msg) const;
  void record_shown_(const std::shared_ptr<MessageEntry> &msg);
  uint32_t display_duration_ms_(const MessageEntry &msg) const;
  void send_message_(const MessageEntry &msg);
  void show_system_message_(const char *intro, const char *text, const char *hint);
  void update_ha_queue_size_();

  // Home Assistant action adapters (actions need void return types and int32_t / by-value arguments)
  void on_delete_message_action_(int32_t message_id) { this->delete_persistent_message(message_id); }
  void on_wipe_database_action_() { this->wipe_and_reinitialize_database(); }
  void on_purge_action_() { this->purge_disabled_messages(); }
  void on_raw_command_action_(std::string payload) { this->send_raw_buse_command(payload); }

  // Configuration
  BUSE120SerialProtocol serial_protocol_;
  std::string database_path_;
  int transition_duration_s_{4};
  int time_sync_interval_s_{60};
  int emergency_priority_threshold_{95};
  bool wipe_database_on_boot_{false};
  InternalGPIOPin *display_enable_pin_{nullptr};
  int purge_interval_hours_{24};
  sensor::Sensor *message_queue_size_sensor_{nullptr};

  std::unique_ptr<B48DatabaseManager> db_manager_;

  // Messages. persistent_messages_ is shared with the httpd task (guarded by message_mutex_);
  // ephemeral_messages_ (sorted by priority, highest first) is only used by the main loop.
  std::mutex message_mutex_;
  std::vector<std::shared_ptr<MessageEntry>> persistent_messages_;
  std::vector<std::shared_ptr<MessageEntry>> ephemeral_messages_;
  std::map<int, time_t> persistent_last_shown_;  // message_id -> when it was last shown
  std::shared_ptr<MessageEntry> current_message_;

  // State machine
  State state_{State::TRANSITION};
  bool state_entered_{true};    // First loop() in the current state
  bool should_interrupt_{false};  // An emergency message arrived
  uint32_t state_change_ms_{0};
  uint32_t current_display_duration_ms_{5000};
  std::atomic<bool> state_machine_paused_{false};

  // Periodic tasks
  uint32_t last_time_sync_ms_{0};
  uint32_t last_ephemeral_check_ms_{0};
  uint32_t last_expiry_check_ms_{0};
  time_t last_purge_time_{0};

  // Cross-task requests
  std::deque<WebOperation> pending_web_ops_;  // Guarded by message_mutex_
  std::atomic<bool> pending_message_cache_refresh_{false};
  std::atomic<bool> restart_requested_{false};
};

}  // namespace b48_display_controller
}  // namespace esphome
