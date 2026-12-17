#include "b48_web_handler.h"
#ifdef USE_B48_WEB_UI

#include "b48_web_index.h"
#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <cinttypes>
#include <cstdlib>
#include <cstring>

namespace esphome {
namespace b48_display_controller {

static const char *const TAG = "b48c.web";
static const char *const UI_PATH = "/b48";
static const char *const API_PREFIX = "/b48/api/v1";

using WebOperation = B48DisplayController::WebOperation;

/// Parses a positive decimal message ID; returns -1 when the text is not one.
static int parse_message_id(const std::string &text) {
  if (text.empty() || text.size() > 9)
    return -1;
  for (char c : text) {
    if (c < '0' || c > '9')
      return -1;
  }
  int id = atoi(text.c_str());
  return id > 0 ? id : -1;
}

static int int_arg(AsyncWebServerRequest *request, const char *name, int default_value) {
  return request->hasArg(name) ? atoi(request->arg(name).c_str()) : default_value;
}

void B48WebHandler::setup() {
  this->base_->init();
  this->base_->add_handler(this);
}

bool B48WebHandler::canHandle(AsyncWebServerRequest *request) const {
  char url_buf[AsyncWebServerRequest::URL_BUF_SIZE];
  StringRef url = request->url_to(url_buf);
  return url == UI_PATH || url.starts_with("/b48/");
}

void B48WebHandler::handleRequest(AsyncWebServerRequest *request) {
  char url_buf[AsyncWebServerRequest::URL_BUF_SIZE];
  std::string url = request->url_to(url_buf).str();
  if (url.size() > 1 && url.back() == '/')
    url.pop_back();  // Accept a trailing slash everywhere
  const bool is_get = request->method() == HTTP_GET;
  const bool is_post = request->method() == HTTP_POST;
  ESP_LOGV(TAG, "%s %s", is_get ? "GET" : "POST", url.c_str());

  if (url == UI_PATH) {
    if (is_get) {
      this->handle_index_(request);
    } else {
      send_json_error_(request, 400, "Method not allowed");
    }
    return;
  }

  const size_t prefix_len = strlen(API_PREFIX);
  if (url.compare(0, prefix_len, API_PREFIX) != 0) {
    send_json_error_(request, 404, "Not found");
    return;
  }
  const std::string path = url.substr(prefix_len);  // e.g. "/status", "/messages/12/delete"

  if (path == "/status" && is_get) {
    this->handle_status_(request);
  } else if (path == "/refresh" && is_post) {
    this->controller_->trigger_cache_refresh();
    send_json_success_(request, "Cache refresh triggered");
  } else if (path == "/restart" && is_post) {
    send_json_success_(request, "Device restarting...");
    this->controller_->request_restart();  // Executed by the main loop after this response is sent
  } else if (path == "/messages") {
    if (is_get) {
      this->handle_messages_list_(request);
    } else if (is_post) {
      this->handle_message_write_(request, WebOperation::CREATE, 0);
    } else {
      send_json_error_(request, 400, "Method not allowed");
    }
  } else if (path.compare(0, 10, "/messages/") == 0) {
    std::string id_text = path.substr(10);
    std::string action;
    size_t slash = id_text.find('/');
    if (slash != std::string::npos) {
      action = id_text.substr(slash + 1);
      id_text.resize(slash);
    }
    int message_id = parse_message_id(id_text);
    if (message_id < 0) {
      send_json_error_(request, 400, "Invalid message ID");
    } else if (action.empty() && is_get) {
      this->handle_message_get_(request, message_id);
    } else if (action.empty() && is_post) {
      this->handle_message_write_(request, WebOperation::UPDATE, message_id);
    } else if (action == "delete" && is_post) {
      this->handle_message_write_(request, WebOperation::DELETE, message_id);
    } else {
      send_json_error_(request, 404, "Unknown action");
    }
  } else {
    send_json_error_(request, 404, "Not found");
  }
}

void B48WebHandler::handle_index_(AsyncWebServerRequest *request) {
  AsyncWebServerResponse *response =
      request->beginResponse(200, "text/html", B48_WEB_INDEX_HTML, B48_WEB_INDEX_HTML_SIZE);
  response->addHeader("Content-Encoding", "gzip");
  response->addHeader("Cache-Control", "max-age=3600");
  request->send(response);
}

void B48WebHandler::handle_status_(AsyncWebServerRequest *request) {
  // Note: AsyncResponseStream::print() has no integer overload (it would pick print(float), giving "8.000000"),
  // so all numbers go through printf.
  AsyncResponseStream *stream = request->beginResponseStream("application/json");
  stream->printf("{\"message_count\":%u,\"uptime_seconds\":%" PRIu32 ",\"device_name\":",
                 static_cast<unsigned>(this->controller_->get_persistent_messages_snapshot().size()), millis() / 1000);
  write_json_string_(stream, App.get_name().str());
  stream->print("}");
  request->send(stream);
}

void B48WebHandler::handle_messages_list_(AsyncWebServerRequest *request) {
  auto messages = this->controller_->get_persistent_messages_snapshot();
  AsyncResponseStream *stream = request->beginResponseStream("application/json");
  stream->print("[");
  for (size_t i = 0; i < messages.size(); i++) {
    if (i > 0)
      stream->print(",");
    write_message_json_(stream, *messages[i]);
  }
  stream->print("]");
  request->send(stream);
}

void B48WebHandler::handle_message_get_(AsyncWebServerRequest *request, int message_id) {
  for (const auto &msg : this->controller_->get_persistent_messages_snapshot()) {
    if (msg->message_id == message_id) {
      AsyncResponseStream *stream = request->beginResponseStream("application/json");
      write_message_json_(stream, *msg);
      request->send(stream);
      return;
    }
  }
  send_json_error_(request, 404, "Message not found");
}

void B48WebHandler::handle_message_write_(AsyncWebServerRequest *request, WebOperation::Type type, int message_id) {
  WebOperation op;
  op.type = type;
  op.message_id = message_id;
  if (type != WebOperation::DELETE) {
    op.priority = int_arg(request, "priority", 50);
    op.line_number = int_arg(request, "line_number", 0);
    op.tarif_zone = int_arg(request, "tarif_zone", 0);
    op.duration_seconds = int_arg(request, "duration_seconds", 0);
    op.static_intro = request->arg("static_intro");
    op.scrolling_message = request->arg("scrolling_message");
    op.next_message_hint = request->arg("next_message_hint");
    if (op.scrolling_message.empty()) {
      send_json_error_(request, 400, "scrolling_message is required");
      return;
    }
  }
  if (!this->controller_->enqueue_web_operation(std::move(op))) {
    send_json_error_(request, 503, "Too many pending changes, try again");
    return;
  }
  send_json_success_(request, "Change scheduled");
}

void B48WebHandler::send_json_error_(AsyncWebServerRequest *request, int code, const char *message) {
  // Messages are fixed strings without characters that need JSON escaping
  std::string body = std::string("{\"error\":\"") + message + "\"}";
  request->send(code, "application/json", body.c_str());
}

void B48WebHandler::send_json_success_(AsyncWebServerRequest *request, const char *message) {
  std::string body = std::string("{\"success\":true,\"message\":\"") + message + "\"}";
  request->send(200, "application/json", body.c_str());
}

void B48WebHandler::write_message_json_(AsyncResponseStream *stream, const MessageEntry &msg) {
  stream->printf("{\"id\":%d,\"priority\":%d,\"line_number\":%d,\"tarif_zone\":%d,\"duration_seconds\":%d,"
                 "\"static_intro\":",
                 msg.message_id, msg.priority, msg.line_number, msg.tarif_zone, msg.duration_seconds);
  write_json_string_(stream, msg.static_intro);
  stream->print(",\"scrolling_message\":");
  write_json_string_(stream, msg.scrolling_message);
  stream->print(",\"next_message_hint\":");
  write_json_string_(stream, msg.next_message_hint);
  stream->print("}");
}

void B48WebHandler::write_json_string_(AsyncResponseStream *stream, const std::string &str) {
  std::string out;
  out.reserve(str.size() + 2);
  out += '"';
  for (char c : str) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char esc[8];
          snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned char>(c));
          out += esc;
        } else {
          out += c;
        }
    }
  }
  out += '"';
  stream->print(out);
}

}  // namespace b48_display_controller
}  // namespace esphome

#endif  // USE_B48_WEB_UI
