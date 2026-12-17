#include "b48_display_controller.h"

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <esp_heap_caps.h>
#include <esp_littlefs.h>
#include <esp_partition.h>

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace esphome {
namespace b48_display_controller {

static const char *const TAG = "b48c.main";

static const char *const LITTLEFS_LABEL = "littlefs";
static const char *const LITTLEFS_BASE_PATH = "/littlefs";

/// time() values before this mean the clock has not been synchronized yet (2024-01-01T00:00:00Z).
static constexpr time_t MIN_VALID_TIME = 1704067200;

static constexpr uint32_t EPHEMERAL_EXPIRY_CHECK_MS = 6 * 1000;
static constexpr uint32_t PERSISTENT_EXPIRY_CHECK_MS = 3600 * 1000;
static constexpr int MAX_DISPLAY_SECONDS = 60;

// Input limits. The display shows at most 15 bytes of intro/hint and ~230 encoded bytes of scrolling text (the
// protocol truncates when sending); these limits only keep the database and RAM bounded against oversized input.
static constexpr size_t MAX_SHORT_TEXT_BYTES = 64;
static constexpr size_t MAX_MESSAGE_TEXT_BYTES = 512;
static constexpr int MAX_DURATION_SECONDS = 365 * 24 * 3600;  // Longer durations are stored as permanent

static bool clock_is_valid() { return time(nullptr) >= MIN_VALID_TIME; }

/// Returns SIZE_MAX when the size cannot be determined (callers must never treat that as "empty").
static size_t get_file_size(const char *path) {
  FILE *f = fopen(path, "r");
  if (f == nullptr)
    return SIZE_MAX;
  size_t size = SIZE_MAX;
  if (fseek(f, 0, SEEK_END) == 0) {
    long pos = ftell(f);
    if (pos >= 0)
      size = static_cast<size_t>(pos);
  }
  fclose(f);
  return size;
}

/// Cuts text to at most max_bytes without splitting a UTF-8 sequence.
static std::string truncate_utf8(const std::string &text, size_t max_bytes) {
  if (text.size() <= max_bytes)
    return text;
  size_t cut = max_bytes;
  while (cut > 0 && (static_cast<unsigned char>(text[cut]) & 0xC0) == 0x80)
    cut--;
  return text.substr(0, cut);
}

/// Clamps the numeric fields to what the IBIS protocol can carry (3 digits) and bounds the texts.
static void normalize_message_fields(int &priority, int &line_number, int &tarif_zone, std::string &static_intro,
                                     std::string &scrolling_message, std::string &next_message_hint) {
  priority = std::clamp(priority, 0, 100);
  line_number = std::clamp(line_number, 0, 999);
  tarif_zone = std::clamp(tarif_zone, 0, 999);
  static_intro = truncate_utf8(B48DatabaseManager::sanitize_for_database_storage(static_intro), MAX_SHORT_TEXT_BYTES);
  scrolling_message =
      truncate_utf8(B48DatabaseManager::sanitize_for_database_storage(scrolling_message), MAX_MESSAGE_TEXT_BYTES);
  next_message_hint =
      truncate_utf8(B48DatabaseManager::sanitize_for_database_storage(next_message_hint), MAX_SHORT_TEXT_BYTES);
}

// ===================================== Setup =====================================

void B48DisplayController::setup() {
  if (this->display_enable_pin_ != nullptr) {
    this->display_enable_pin_->setup();
    this->display_enable_pin_->digital_write(true);
  }

  this->register_actions_();

  bool db_ok = this->initialize_filesystem_() && this->initialize_database_();
  if (db_ok && this->wipe_database_on_boot_) {
    ESP_LOGW(TAG, "wipe_database_on_boot is enabled, wiping the database");
    db_ok = this->wipe_and_reinitialize_database();
  }
  if (db_ok)
    this->refresh_message_cache_();

  if (db_ok) {
    this->show_system_message_("Loading", "System ready with database.", "DB Ready");
  } else {
    ESP_LOGE(TAG, "Running without database: messages are kept in RAM only");
    this->show_system_message_("Loading", "System running in no-database mode.", "No DB");
  }
  this->update_ha_queue_size_();
  this->enter_state_(State::TRANSITION);
}

void B48DisplayController::register_actions_() {
  // Home Assistant actions (requires `api: custom_services: true`, checked by the config validation)
  this->register_service(&B48DisplayController::on_delete_message_action_, "delete_persistent_message",
                         {"message_id"});
  this->register_service(&B48DisplayController::on_wipe_database_action_, "wipe_database");
  this->register_service(&B48DisplayController::format_storage, "format_storage");
  this->register_service(&B48DisplayController::dump_database_for_diagnostics, "dump_messages_for_diagnostics");
  this->register_service(&B48DisplayController::on_purge_action_, "purge_disabled_messages");
  this->register_service(&B48DisplayController::display_filesystem_stats, "display_filesystem_stats");
  this->register_service(&B48DisplayController::on_raw_command_action_, "send_raw_buse_command", {"payload"});
  this->register_service(&B48DisplayController::pause_state_machine, "pause_display_state_machine");
  this->register_service(&B48DisplayController::resume_state_machine, "resume_display_state_machine");
}

/// Whether block 0 or 1 of the partition holds a LittleFS superblock ("littlefs" at offset 8 of a metadata block).
/// Errs on the side of "yes" when the flash cannot be read, so that nothing gets formatted on a read error.
static bool has_littlefs_superblock(const esp_partition_t *partition) {
  static constexpr uint32_t BLOCK_SIZE = 4096;  // esp_littlefs uses the flash sector size
  for (uint32_t block = 0; block < 2; block++) {
    char buf[16];
    if (esp_partition_read(partition, block * BLOCK_SIZE, buf, sizeof(buf)) != ESP_OK)
      return true;
    if (memcmp(buf + 8, "littlefs", 8) == 0)
      return true;
  }
  return false;
}

bool B48DisplayController::initialize_filesystem_() {
  // The partition keeps its SPIFFS subtype (that is how the devices were flashed), it is mounted as LittleFS.
  const esp_partition_t *partition =
      esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, LITTLEFS_LABEL);
  if (partition == nullptr) {
    ESP_LOGE(TAG, "No data partition labelled '%s', check the partition table", LITTLEFS_LABEL);
    return false;
  }

  esp_vfs_littlefs_conf_t conf{};
  conf.base_path = LITTLEFS_BASE_PATH;
  conf.partition_label = LITTLEFS_LABEL;
  conf.format_if_mount_failed = false;
  esp_err_t err = esp_vfs_littlefs_register(&conf);
  if (err == ESP_FAIL) {
    // ESP_FAIL is any failed mount: an erased partition, but also a flash read error, out of memory or a filesystem
    // written by a newer littlefs. Only a partition without any LittleFS superblock is formatted automatically;
    // otherwise the data is kept and the device runs without database (format_storage action to start over).
    if (has_littlefs_superblock(partition)) {
      ESP_LOGE(TAG, "LittleFS mount failed although the partition contains a filesystem; not formatting it. "
                    "Use the format_storage action to start over");
      return false;
    }
    ESP_LOGW(TAG, "No filesystem on the '%s' partition, formatting it", LITTLEFS_LABEL);
    err = esp_littlefs_format(LITTLEFS_LABEL);
    if (err == ESP_OK)
      err = esp_vfs_littlefs_register(&conf);
  }
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Cannot mount LittleFS: %s", esp_err_to_name(err));
    return false;
  }
  this->log_filesystem_stats_();
  return true;
}

bool B48DisplayController::initialize_database_() {
  if (this->database_path_.empty())
    return false;
  for (int attempt = 1; attempt <= 3; attempt++) {
    auto db = std::make_unique<B48DatabaseManager>(this->database_path_);
    if (db->initialize()) {
      this->db_manager_ = std::move(db);
      return true;
    }
    ESP_LOGW(TAG, "Database initialization failed (attempt %d of 3)", attempt);
    delay(200);
  }
  return false;
}

void B48DisplayController::log_filesystem_stats_() {
  ESP_LOGI(TAG, "Free heap: %zu bytes (minimum %zu)", heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
           heap_caps_get_minimum_free_size(MALLOC_CAP_DEFAULT));
  size_t total = 0, used = 0;
  if (esp_littlefs_info(LITTLEFS_LABEL, &total, &used) != ESP_OK) {
    ESP_LOGW(TAG, "LittleFS info unavailable");
    return;
  }
  ESP_LOGI(TAG, "LittleFS: %zu of %zu bytes used (%.1f%%)", used, total, total > 0 ? used * 100.0f / total : 0.0f);
  if (total - used < 16384)
    ESP_LOGW(TAG, "LittleFS is almost full (%zu bytes free), database writes may fail", total - used);
  size_t db_size = get_file_size(this->database_path_.c_str());
  if (db_size != SIZE_MAX)
    ESP_LOGI(TAG, "Database %s: %zu bytes", this->database_path_.c_str(), db_size);
}

void B48DisplayController::dump_config() {
  ESP_LOGCONFIG(TAG, "B48 Display Controller:");
  ESP_LOGCONFIG(TAG, "  Database: %s (%s)", this->database_path_.c_str(), this->db_manager_ ? "open" : "unavailable");
  ESP_LOGCONFIG(TAG, "  Transition duration: %d s", this->transition_duration_s_);
  ESP_LOGCONFIG(TAG, "  Time sync interval: %d s", this->time_sync_interval_s_);
  ESP_LOGCONFIG(TAG, "  Emergency priority threshold: %d", this->emergency_priority_threshold_);
  ESP_LOGCONFIG(TAG, "  Purge interval: %d h", this->purge_interval_hours_);
  LOG_PIN("  Display enable pin: ", this->display_enable_pin_);
  std::lock_guard<std::mutex> lock(this->message_mutex_);
  ESP_LOGCONFIG(TAG, "  Messages: %zu persistent, %zu ephemeral%s", this->persistent_messages_.size(),
                this->ephemeral_messages_.size(), this->state_machine_paused_.load() ? ", state machine PAUSED" : "");
}

void B48DisplayController::on_shutdown() {
  // Close the database cleanly before a reboot (every commit is already durable on its own)
  this->db_manager_.reset();
}

// ===================================== Main loop =====================================

void B48DisplayController::loop() {
  if (this->restart_requested_.exchange(false)) {
    ESP_LOGW(TAG, "Restart requested via web API");
    App.safe_reboot();
  }

  // Web UI changes and cache refreshes are handled even while the state machine is paused
  this->process_pending_web_operations_();
  if (this->pending_message_cache_refresh_.exchange(false))
    this->refresh_message_cache_();
  this->run_maintenance_();

  if (this->state_machine_paused_.load())
    return;
  switch (this->state_) {
    case State::TRANSITION:
      this->run_transition_();
      break;
    case State::DISPLAY:
      this->run_display_();
      break;
  }
  this->sync_display_time_();
}

void B48DisplayController::process_pending_web_operations_() {
  // One operation per loop() (each is a database commit that rewrites the file on LittleFS), executed WITHOUT
  // holding message_mutex_ (std::mutex is not recursive and the operations lock it themselves).
  WebOperation op;
  {
    std::lock_guard<std::mutex> lock(this->message_mutex_);
    if (this->pending_web_ops_.empty())
      return;
    op = std::move(this->pending_web_ops_.front());
    this->pending_web_ops_.pop_front();
  }
  switch (op.type) {
    case WebOperation::CREATE:
      this->add_message(op.priority, op.line_number, op.tarif_zone, op.static_intro, op.scrolling_message,
                        op.next_message_hint, op.duration_seconds, "WebUI", false);
      break;
    case WebOperation::UPDATE:
      this->update_message(op.message_id, op.priority, true, op.line_number, op.tarif_zone, op.static_intro,
                           op.scrolling_message, op.next_message_hint, op.duration_seconds, "WebUI");
      break;
    case WebOperation::DELETE:
      this->delete_persistent_message(op.message_id);
      break;
  }
}

bool B48DisplayController::refresh_message_cache_() {
  std::vector<std::shared_ptr<MessageEntry>> messages;
  if (!this->db_manager_ || !this->db_manager_->get_active_persistent_messages(messages))
    return false;  // Keep the current cache when the database cannot be read
  // Forget display times of messages that are gone
  for (auto it = this->persistent_last_shown_.begin(); it != this->persistent_last_shown_.end();) {
    bool exists = std::any_of(messages.begin(), messages.end(),
                              [&](const auto &msg) { return msg->message_id == it->first; });
    it = exists ? std::next(it) : this->persistent_last_shown_.erase(it);
  }
  {
    std::lock_guard<std::mutex> lock(this->message_mutex_);
    this->persistent_messages_ = std::move(messages);
  }
  this->update_ha_queue_size_();
  return true;
}

void B48DisplayController::run_maintenance_() {
  const uint32_t now_ms = millis();

  if (now_ms - this->last_ephemeral_check_ms_ >= EPHEMERAL_EXPIRY_CHECK_MS) {
    this->last_ephemeral_check_ms_ = now_ms;
    const time_t now = time(nullptr);
    size_t before = this->ephemeral_messages_.size();
    this->ephemeral_messages_.erase(
        std::remove_if(this->ephemeral_messages_.begin(), this->ephemeral_messages_.end(),
                       [now](const auto &msg) { return msg->expiry_time > 0 && msg->expiry_time <= now; }),
        this->ephemeral_messages_.end());
    if (this->ephemeral_messages_.size() != before) {
      ESP_LOGI(TAG, "%zu ephemeral messages expired", before - this->ephemeral_messages_.size());
      this->update_ha_queue_size_();
    }
  }

  if (!this->db_manager_ || !clock_is_valid())
    return;  // Expiry and purging are based on wall-clock time

  if (now_ms - this->last_expiry_check_ms_ >= PERSISTENT_EXPIRY_CHECK_MS) {
    this->last_expiry_check_ms_ = now_ms;
    if (this->db_manager_->expire_old_messages() > 0)
      this->pending_message_cache_refresh_.store(true);
  }

  const time_t now = time(nullptr);
  if (this->last_purge_time_ == 0) {
    this->last_purge_time_ = now;
  } else if (difftime(now, this->last_purge_time_) >= this->purge_interval_hours_ * 3600.0) {
    this->last_purge_time_ = now;
    this->purge_disabled_messages();
  }
}

void B48DisplayController::sync_display_time_() {
  if (this->time_sync_interval_s_ <= 0)
    return;
  const uint32_t now_ms = millis();
  if (now_ms - this->last_time_sync_ms_ < static_cast<uint32_t>(this->time_sync_interval_s_) * 1000)
    return;
  const time_t now = time(nullptr);
  if (now < MIN_VALID_TIME)
    return;  // Not synchronized yet: don't show 00:00 on the display
  struct tm local {};
  localtime_r(&now, &local);
  this->serial_protocol_.send_time_update(local.tm_hour, local.tm_min);
  this->last_time_sync_ms_ = now_ms;
}

// ===================================== Display state machine =====================================

void B48DisplayController::enter_state_(State state) {
  this->state_ = state;
  this->state_change_ms_ = millis();
  this->state_entered_ = true;
}

void B48DisplayController::run_transition_() {
  bool skip_wait = false;
  if (this->state_entered_ || this->should_interrupt_) {
    // Cycle 6 is shown while the next message's texts are sent; an emergency message skips the wait
    skip_wait = this->should_interrupt_;
    this->state_entered_ = false;
    this->should_interrupt_ = false;
    this->serial_protocol_.switch_to_cycle(6);
    this->current_message_ = this->select_next_message_();
    if (this->current_message_) {
      this->current_display_duration_ms_ = this->display_duration_ms_(*this->current_message_);
      this->send_message_(*this->current_message_);
    } else {
      this->current_display_duration_ms_ = 5000;
      this->show_system_message_("Base48", "This is fallback message. Something is wrong.", "0xDEADBEEF__");
    }
  }
  if (!skip_wait && millis() - this->state_change_ms_ < static_cast<uint32_t>(this->transition_duration_s_) * 1000)
    return;
  this->serial_protocol_.switch_to_cycle(0);
  this->enter_state_(State::DISPLAY);
}

void B48DisplayController::run_display_() {
  if (!this->should_interrupt_ && millis() - this->state_change_ms_ < this->current_display_duration_ms_)
    return;
  this->record_shown_(this->current_message_);
  this->current_message_ = nullptr;
  this->enter_state_(State::TRANSITION);
}

/**
 * Picks the message to show next. An emergency message (ephemeral, priority >= threshold) always wins. Otherwise
 * every message gets a weight (ephemeral 0.6, persistent 0.4, plus priority / 100), reduced for messages shown
 * recently, and the highest weight wins (ties: ephemeral first, then by priority and message ID).
 */
std::shared_ptr<MessageEntry> B48DisplayController::select_next_message_() {
  const time_t now = time(nullptr);
  std::vector<std::shared_ptr<MessageEntry>> candidates = this->ephemeral_messages_;
  {
    std::lock_guard<std::mutex> lock(this->message_mutex_);
    candidates.insert(candidates.end(), this->persistent_messages_.begin(), this->persistent_messages_.end());
  }

  std::shared_ptr<MessageEntry> best;
  float best_weight = -1.0f;
  for (const auto &msg : candidates) {
    if (msg->expiry_time > 0 && msg->expiry_time <= now)
      continue;  // Expired, not cleaned up yet
    if (msg->is_ephemeral && msg->priority >= this->emergency_priority_threshold_) {
      ESP_LOGI(TAG, "Showing emergency message (priority %d)", msg->priority);
      return msg;  // Ephemeral messages come first, sorted by priority
    }

    float weight = (msg->is_ephemeral ? 0.6f : 0.4f) + msg->priority / 100.0f;
    const time_t last_shown = this->last_shown_time_(*msg);
    if (last_shown > 0) {
      const time_t ago = now - last_shown;
      weight *= ago < 300 ? 0.15f : ago < 900 ? 0.4f : ago < 5400 ? 0.7f : 1.0f;
    }
    ESP_LOGV(TAG, "  candidate id=%d prio=%d weight=%.3f last_shown=%lds ago", msg->message_id, msg->priority, weight,
             last_shown > 0 ? static_cast<long>(now - last_shown) : -1L);
    if (weight > best_weight) {
      best = msg;
      best_weight = weight;
    }
  }

  if (best) {
    ESP_LOGD(TAG, "Next: %s message %d (priority %d, weight %.2f, %zu candidates): %s",
             best->is_ephemeral ? "ephemeral" : "persistent", best->message_id, best->priority, best_weight,
             candidates.size(), best->static_intro.c_str());
  } else {
    ESP_LOGD(TAG, "No message to show");
  }
  return best;
}

time_t B48DisplayController::last_shown_time_(const MessageEntry &msg) const {
  if (msg.is_ephemeral)
    return msg.last_display_time;
  auto it = this->persistent_last_shown_.find(msg.message_id);
  return it != this->persistent_last_shown_.end() ? it->second : 0;
}

void B48DisplayController::record_shown_(const std::shared_ptr<MessageEntry> &msg) {
  if (!msg)
    return;
  const time_t now = time(nullptr);
  if (msg->is_ephemeral) {
    msg->last_display_time = now;
  } else {
    this->persistent_last_shown_[msg->message_id] = now;
  }
}

uint32_t B48DisplayController::display_duration_ms_(const MessageEntry &msg) const {
  // Ephemeral messages stay until they expire; persistent ones get time to scroll (~3 characters per second).
  long seconds = msg.is_ephemeral ? static_cast<long>(msg.expiry_time - time(nullptr))
                                  : static_cast<long>((5 + msg.scrolling_message.length()) / 3);
  return static_cast<uint32_t>(std::clamp(seconds, 1L, static_cast<long>(MAX_DISPLAY_SECONDS))) * 1000;
}

void B48DisplayController::send_message_(const MessageEntry &msg) {
  this->serial_protocol_.send_line_number(msg.line_number);
  this->serial_protocol_.send_tarif_zone(msg.tarif_zone);
  this->serial_protocol_.send_static_intro(msg.static_intro);
  this->serial_protocol_.send_scrolling_message(msg.scrolling_message);
  this->serial_protocol_.send_next_message_hint(msg.next_message_hint);
}

void B48DisplayController::show_system_message_(const char *intro, const char *text, const char *hint) {
  this->send_message_(MessageEntry(-1, 48, 101, intro, text, hint, 0, true));
}

void B48DisplayController::update_ha_queue_size_() {
  if (this->message_queue_size_sensor_ == nullptr)
    return;
  size_t total = this->ephemeral_messages_.size();
  {
    std::lock_guard<std::mutex> lock(this->message_mutex_);
    total += this->persistent_messages_.size();
  }
  auto *sensor = this->message_queue_size_sensor_;
  if (!sensor->has_state() || sensor->get_state() != static_cast<float>(total))
    sensor->publish_state(total);
}

// ===================================== Message management =====================================

bool B48DisplayController::add_message(int priority, int line_number, int tarif_zone, const std::string &static_intro,
                                       const std::string &scrolling_message, const std::string &next_message_hint,
                                       int duration_seconds, const std::string &source_info, bool check_duplicates) {
  std::string intro = static_intro, text = scrolling_message, hint = next_message_hint;
  normalize_message_fields(priority, line_number, tarif_zone, intro, text, hint);
  if (text.empty()) {
    ESP_LOGW(TAG, "Ignoring message with empty scrolling text");
    return false;
  }
  if (duration_seconds > 0 && !clock_is_valid())
    ESP_LOGW(TAG, "Clock not synchronized yet, the expiry of this message will be wrong");

  // Short durations are ephemeral (RAM only). Without a database every message is ephemeral.
  bool ephemeral = duration_seconds > 0 && duration_seconds < EPHEMERAL_DURATION_THRESHOLD_SECONDS;
  if (!ephemeral && !this->db_manager_) {
    ESP_LOGW(TAG, "No database, keeping message in RAM only");
    ephemeral = true;
    if (duration_seconds <= 0)
      duration_seconds = EPHEMERAL_DURATION_THRESHOLD_SECONDS;
  }

  if (ephemeral) {
    auto msg = std::make_shared<MessageEntry>(-1, line_number, tarif_zone, intro, text, hint, priority, true);
    msg->expiry_time = time(nullptr) + duration_seconds;
    this->ephemeral_messages_.push_back(msg);
    std::stable_sort(this->ephemeral_messages_.begin(), this->ephemeral_messages_.end(),
                     [](const auto &a, const auto &b) { return a->priority > b->priority; });
    ESP_LOGI(TAG, "Added ephemeral message for %ds (priority %d): %.30s", duration_seconds, priority, text.c_str());
    if (priority >= this->emergency_priority_threshold_)
      this->should_interrupt_ = true;
    this->update_ha_queue_size_();
    return true;
  }

  if (duration_seconds < 0 || duration_seconds > MAX_DURATION_SECONDS)
    duration_seconds = 0;  // Permanent
  bool success = this->db_manager_->add_persistent_message(priority, line_number, tarif_zone, intro, text, hint,
                                                           duration_seconds,
                                                           source_info.empty() ? "Persistent" : source_info,
                                                           check_duplicates);
  if (success)
    this->pending_message_cache_refresh_.store(true);
  return success;
}

bool B48DisplayController::update_message(int message_id, int priority, bool is_enabled, int line_number,
                                          int tarif_zone, const std::string &static_intro,
                                          const std::string &scrolling_message, const std::string &next_message_hint,
                                          int duration_seconds, const std::string &source_info) {
  if (!this->db_manager_) {
    ESP_LOGE(TAG, "No database, cannot update message %d", message_id);
    return false;
  }
  std::string intro = static_intro, text = scrolling_message, hint = next_message_hint;
  normalize_message_fields(priority, line_number, tarif_zone, intro, text, hint);
  if (text.empty()) {
    ESP_LOGW(TAG, "Ignoring update of message %d with empty scrolling text", message_id);
    return false;
  }
  if (duration_seconds < 0 || duration_seconds > MAX_DURATION_SECONDS)
    duration_seconds = 0;

  bool success = this->db_manager_->update_persistent_message(message_id, priority, is_enabled, line_number,
                                                              tarif_zone, intro, text, hint, duration_seconds,
                                                              source_info);
  if (success)
    this->pending_message_cache_refresh_.store(true);
  return success;
}

bool B48DisplayController::delete_persistent_message(int message_id) {
  if (!this->db_manager_) {
    ESP_LOGE(TAG, "No database, cannot delete message %d", message_id);
    return false;
  }
  bool success = this->db_manager_->delete_persistent_message(message_id);
  if (success)
    this->pending_message_cache_refresh_.store(true);
  return success;
}

bool B48DisplayController::wipe_and_reinitialize_database() {
  if (!this->db_manager_) {
    ESP_LOGE(TAG, "No database to wipe");
    return false;
  }
  ESP_LOGW(TAG, "Wiping the database");
  this->db_manager_->wipe_database();
  this->ephemeral_messages_.clear();
  this->persistent_last_shown_.clear();
  if (!this->db_manager_->initialize()) {
    ESP_LOGE(TAG, "Database re-initialization failed, running without database");
    this->db_manager_.reset();
    std::lock_guard<std::mutex> lock(this->message_mutex_);
    this->persistent_messages_.clear();
    return false;
  }
  this->pending_message_cache_refresh_.store(true);
  return true;
}

void B48DisplayController::format_storage() {
  ESP_LOGW(TAG, "Formatting the storage partition, all messages are lost");
  this->db_manager_.reset();
  esp_vfs_littlefs_unregister(LITTLEFS_LABEL);  // Fails harmlessly when it is not mounted
  esp_err_t err = esp_littlefs_format(LITTLEFS_LABEL);
  ESP_LOGW(TAG, "Format: %s, rebooting", esp_err_to_name(err));
  App.safe_reboot();
}

bool B48DisplayController::purge_disabled_messages() {
  if (!this->db_manager_)
    return false;
  int purged = this->db_manager_->purge_disabled_messages();
  if (purged > 0)
    this->log_filesystem_stats_();
  return purged >= 0;
}

void B48DisplayController::dump_database_for_diagnostics() {
  if (!this->db_manager_) {
    ESP_LOGE(TAG, "No database to dump");
    return;
  }
  this->db_manager_->dump_all_messages();
  std::lock_guard<std::mutex> lock(this->message_mutex_);
  ESP_LOGI(TAG, "Cache: %zu persistent, %zu ephemeral messages", this->persistent_messages_.size(),
           this->ephemeral_messages_.size());
}

// ===================================== Thread-safe interface =====================================

bool B48DisplayController::enqueue_web_operation(WebOperation op) {
  std::lock_guard<std::mutex> lock(this->message_mutex_);
  if (this->pending_web_ops_.size() >= MAX_PENDING_WEB_OPERATIONS) {
    ESP_LOGW(TAG, "Web operation queue full, rejecting request");
    return false;
  }
  this->pending_web_ops_.push_back(std::move(op));
  return true;
}

std::vector<std::shared_ptr<MessageEntry>> B48DisplayController::get_persistent_messages_snapshot() {
  std::lock_guard<std::mutex> lock(this->message_mutex_);
  return this->persistent_messages_;
}

// ===================================== Manual display control =====================================

void B48DisplayController::send_raw_buse_command(const std::string &raw_payload) {
  if (!this->state_machine_paused_.load()) {
    ESP_LOGW(TAG, "Raw command ignored: pause the display state machine first");
    return;
  }
  // "\xHH" escapes allow sending arbitrary bytes from Home Assistant
  std::string payload;
  payload.reserve(raw_payload.size());
  for (size_t i = 0; i < raw_payload.size(); i++) {
    if (raw_payload[i] == '\\' && i + 3 < raw_payload.size() &&
        (raw_payload[i + 1] == 'x' || raw_payload[i + 1] == 'X') &&
        isxdigit(static_cast<unsigned char>(raw_payload[i + 2])) &&
        isxdigit(static_cast<unsigned char>(raw_payload[i + 3]))) {
      payload.push_back(static_cast<char>(strtol(raw_payload.substr(i + 2, 2).c_str(), nullptr, 16)));
      i += 3;
    } else {
      payload.push_back(raw_payload[i]);
    }
  }
  ESP_LOGI(TAG, "Sending raw command (%zu bytes)", payload.size());
  this->serial_protocol_.send_command(payload);
}

void B48DisplayController::pause_state_machine() {
  ESP_LOGW(TAG, "Display state machine paused");
  this->state_machine_paused_.store(true);
}

void B48DisplayController::resume_state_machine() {
  ESP_LOGW(TAG, "Display state machine resumed");
  this->state_machine_paused_.store(false);
  this->enter_state_(State::TRANSITION);
  this->should_interrupt_ = true;  // Show the next message right away
}

}  // namespace b48_display_controller
}  // namespace esphome
