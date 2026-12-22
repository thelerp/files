#include "FileManagerDbus.hpp"

#include "fs/location.h"

#include <QByteArray>
#include <QFile>

// Avoid Qt keyword macro collisions with GLib/GIO struct fields (e.g. GDBusInterfaceInfo::signals).
#ifdef signals
#undef signals
#endif
#ifdef slots
#undef slots
#endif
#ifdef emit
#undef emit
#endif
#include <gio/gio.h>

#include <exception>
#include <optional>
#include <string_view>
#include <utility>

namespace lerp::files {

namespace {

constexpr const char* kBusName = "org.freedesktop.FileManager1";
constexpr const char* kObjectPath = "/org/freedesktop/FileManager1";
constexpr const char* kIntrospection = R"(<node>
  <interface name="org.freedesktop.FileManager1">
    <method name="ShowFolders">
      <arg type="as" name="URIs" direction="in"/>
      <arg type="s" name="StartupId" direction="in"/>
    </method>
    <method name="ShowItems">
      <arg type="as" name="URIs" direction="in"/>
      <arg type="s" name="StartupId" direction="in"/>
    </method>
    <method name="ShowItemProperties">
      <arg type="as" name="URIs" direction="in"/>
      <arg type="s" name="StartupId" direction="in"/>
    </method>
  </interface>
</node>)";

std::optional<QString> parseUriOrPath(const char* text) {
  if (!text || *text == '\0') {
    return std::nullopt;
  }
  if (g_path_is_absolute(text)) {
    return QFile::decodeName(QByteArray(text));
  }
  try {
    const auto location = luciole::Location::fromUri(text);
    if (location.isNative()) {
      if (const auto native = location.nativePath()) {
        return QFile::decodeName(QByteArray(native->data(), static_cast<qsizetype>(native->size())));
      }
    }
    return QString::fromStdString(location.uri());
  } catch (const std::exception&) {
    return std::nullopt;
  }
}

} // namespace

struct FileManagerDbus::Impl {
  std::function<void(FileManagerDbusRequest)> onRequest;
  GDBusNodeInfo* node = nullptr;
  GDBusConnection* connection = nullptr;
  guint owner = 0;
  guint registration = 0;

  explicit Impl(std::function<void(FileManagerDbusRequest)> cb)
      : onRequest(std::move(cb))
      , node(g_dbus_node_info_new_for_xml(kIntrospection, nullptr)) {
    if (node != nullptr && node->interfaces != nullptr && node->interfaces[0] != nullptr) {
      owner = g_bus_own_name(
          G_BUS_TYPE_SESSION,
          kBusName,
          G_BUS_NAME_OWNER_FLAGS_NONE,
          busAcquired,
          nullptr,
          nullptr,
          this,
          nullptr);
    }
  }

  ~Impl() {
    release();
    if (node != nullptr) {
      g_dbus_node_info_unref(node);
      node = nullptr;
    }
  }

  void release() {
    if (registration != 0 && connection != nullptr) {
      g_dbus_connection_unregister_object(connection, registration);
      registration = 0;
    }
    if (owner != 0) {
      g_bus_unown_name(owner);
      owner = 0;
    }
    if (connection != nullptr) {
      g_object_unref(connection);
      connection = nullptr;
    }
  }

  static void busAcquired(GDBusConnection* conn, const char* /*name*/, gpointer data) {
    auto* self = static_cast<Impl*>(data);
    if (!self || !conn || !self->node || !self->node->interfaces || !self->node->interfaces[0]) {
      return;
    }
    static const GDBusInterfaceVTable vtable = {
        .method_call = methodCall,
        .get_property = nullptr,
        .set_property = nullptr,
        .padding = {nullptr},
    };
    GError* error = nullptr;
    self->registration = g_dbus_connection_register_object(
        conn, kObjectPath, self->node->interfaces[0], &vtable, self, nullptr, &error);
    if (self->registration == 0) {
      if (error != nullptr) {
        g_error_free(error);
      }
      return;
    }
    self->connection = G_DBUS_CONNECTION(g_object_ref(conn));
  }

  static void methodCall(
      GDBusConnection* /*conn*/,
      const char* /*sender*/,
      const char* /*path*/,
      const char* /*interface*/,
      const char* method,
      GVariant* parameters,
      GDBusMethodInvocation* invocation,
      gpointer data) {
    auto* self = static_cast<Impl*>(data);
    FileManagerDbusRequest request;
    const std::string_view name(method ? method : "");
    if (name == "ShowFolders") {
      request.kind = FileManagerDbusRequest::Kind::Folders;
    } else if (name == "ShowItems") {
      request.kind = FileManagerDbusRequest::Kind::Items;
    } else if (name == "ShowItemProperties") {
      request.kind = FileManagerDbusRequest::Kind::ItemProperties;
    } else {
      g_dbus_method_invocation_return_error(
          invocation, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD, "Unknown method %s", method ? method : "");
      return;
    }

    const char** uris = nullptr;
    const char* startupId = nullptr;
    g_variant_get(parameters, "(^a&s&s)", &uris, &startupId);
    (void)startupId;
    if (uris != nullptr) {
      for (const char** uri = uris; *uri != nullptr; ++uri) {
        if (auto parsed = parseUriOrPath(*uri)) {
          request.urisOrPaths.push_back(std::move(*parsed));
        }
      }
      g_free(static_cast<gpointer>(uris));
    }

    if (request.urisOrPaths.empty()) {
      g_dbus_method_invocation_return_error_literal(
          invocation, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS, "No valid URI to show");
      return;
    }

    if (!self || !self->onRequest) {
      g_dbus_method_invocation_return_value(invocation, nullptr);
      return;
    }

    // Exceptions must not unwind through GLib's C frames.
    try {
      self->onRequest(std::move(request));
      g_dbus_method_invocation_return_value(invocation, nullptr);
    } catch (const std::exception& error) {
      g_dbus_method_invocation_return_error_literal(
          invocation, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, error.what());
    } catch (...) {
      g_dbus_method_invocation_return_error_literal(
          invocation, G_DBUS_ERROR, G_DBUS_ERROR_FAILED, "Request failed");
    }
  }
};

FileManagerDbus::FileManagerDbus(std::function<void(FileManagerDbusRequest)> onRequest)
    : m_impl(std::make_unique<Impl>(std::move(onRequest))) {}

FileManagerDbus::~FileManagerDbus() = default;

void FileManagerDbus::release() {
  if (m_impl) {
    m_impl->release();
  }
}

} // namespace lerp::files
