#include <gio/gio.h>

namespace {
const bool kGioPrimed = [] {
  // Prime GIO's process-global mount/extension-point registry before concurrent tests
  // run under G_DEBUG=fatal-warnings + GIO_USE_VFS=local.
  GFile* root = g_file_new_for_path("/");
  GFileInfo* info = g_file_query_filesystem_info(root, G_FILE_ATTRIBUTE_FILESYSTEM_READONLY, nullptr, nullptr);
  g_clear_object(&info);
  g_object_unref(root);
  return true;
}();
} // namespace
