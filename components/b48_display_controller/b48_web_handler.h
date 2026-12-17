#pragma once

#include "esphome/core/defines.h"
#ifdef USE_B48_WEB_UI

#include "esphome/core/component.h"
#include "esphome/components/web_server_base/web_server_base.h"
#include "b48_display_controller.h"

namespace esphome {
namespace b48_display_controller {

/**
 * REST API (/b48/api/v1/...) and admin UI (/b48/) on ESPHome's web server.
 *
 * Runs in the httpd task, so it never touches the database: reads come from the controller's message cache
 * snapshot, modifications are queued and executed by the controller in the main loop.
 *
 * Routes (ESP-IDF's httpd only does GET/POST):
 *   GET  /b48/                          admin UI
 *   GET  /b48/api/v1/status             {"message_count", "uptime_seconds", "device_name"}
 *   POST /b48/api/v1/refresh            reload the message cache from the database
 *   POST /b48/api/v1/restart            reboot the device
 *   GET  /b48/api/v1/messages           list of active persistent messages
 *   POST /b48/api/v1/messages           create (form fields as in the UI)
 *   GET  /b48/api/v1/messages/{id}      one message
 *   POST /b48/api/v1/messages/{id}      update
 *   POST /b48/api/v1/messages/{id}/delete
 */
class B48WebHandler : public AsyncWebHandler, public Component {
 public:
  B48WebHandler(web_server_base::WebServerBase *base, B48DisplayController *controller)
      : base_(base), controller_(controller) {}

  void setup() override;
  float get_setup_priority() const override { return setup_priority::WIFI - 1.0f; }

  bool canHandle(AsyncWebServerRequest *request) const override;
  void handleRequest(AsyncWebServerRequest *request) override;

 protected:
  void handle_index_(AsyncWebServerRequest *request);
  void handle_status_(AsyncWebServerRequest *request);
  void handle_messages_list_(AsyncWebServerRequest *request);
  void handle_message_get_(AsyncWebServerRequest *request, int message_id);
  void handle_message_write_(AsyncWebServerRequest *request, B48DisplayController::WebOperation::Type type,
                             int message_id);

  static void send_json_error_(AsyncWebServerRequest *request, int code, const char *message);
  static void send_json_success_(AsyncWebServerRequest *request, const char *message);
  static void write_message_json_(AsyncResponseStream *stream, const MessageEntry &msg);
  static void write_json_string_(AsyncResponseStream *stream, const std::string &str);

  web_server_base::WebServerBase *base_;
  B48DisplayController *controller_;
};

}  // namespace b48_display_controller
}  // namespace esphome

#endif  // USE_B48_WEB_UI
