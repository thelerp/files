#include "GioHelpers.h"

// Keep GLib/GIO completely isolated from Qt headers to avoid macro collisions
// with Qt's `signals` / `slots` / `emit` keywords.
#include <gio/gdesktopappinfo.h>
#include <gio/gio.h>

#include <algorithm>
#include <filesystem>
#include <set>

namespace lerp::files::gio {

namespace {

std::string takeStr(char* s) {
  if (!s) return {};
  std::string out(s);
  g_free(s);
  return out;
}

bool deleteGFileRecursive(GFile* file, std::string* errorOut) {
  if (!file) return false;
  GError* err = nullptr;
  GFileInfo* info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS,
                                      nullptr, &err);
  if (!info) {
    if (err) {
      if (errorOut && err->message) *errorOut = err->message;
      g_error_free(err);
    }
    return false;
  }
  const GFileType ftype = g_file_info_get_file_type(info);
  g_object_unref(info);

  if (ftype == G_FILE_TYPE_DIRECTORY) {
    GFileEnumerator* en = g_file_enumerate_children(file, G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
                                                    G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, nullptr, nullptr);
    if (en) {
      while (GFileInfo* childInfo = g_file_enumerator_next_file(en, nullptr, nullptr)) {
        GFile* child = g_file_enumerator_get_child(en, childInfo);
        if (child) {
          deleteGFileRecursive(child, nullptr);
          g_object_unref(child);
        }
        g_object_unref(childInfo);
      }
      g_file_enumerator_close(en, nullptr, nullptr);
      g_object_unref(en);
    }
  }

  const gboolean ok = g_file_delete(file, nullptr, &err);
  if (!ok && err) {
    if (errorOut && err->message) *errorOut = err->message;
    g_error_free(err);
  }
  return ok != FALSE;
}

} // namespace

bool trashPath(const std::string& path, std::string* errorOut) {
  GFile* file = g_file_new_for_path(path.c_str());
  if (!file) {
    if (errorOut) *errorOut = "Could not create GIO file handle";
    return false;
  }

  GError* err = nullptr;
  const gboolean ok = g_file_trash(file, nullptr, &err);
  g_object_unref(file);

  if (!ok) {
    if (errorOut) {
      *errorOut = err && err->message ? err->message : "Trash operation failed";
    }
    if (err) g_error_free(err);
    return false;
  }
  return true;
}

bool launchPath(const std::string& path, std::string* errorOut) {
  GFile* file = g_file_new_for_path(path.c_str());
  if (!file) {
    if (errorOut) *errorOut = "Could not create GIO file handle";
    return false;
  }

  char* uri = g_file_get_uri(file);
  g_object_unref(file);
  if (!uri) {
    if (errorOut) *errorOut = "Could not resolve file URI";
    return false;
  }

  GError* err = nullptr;
  const gboolean ok = g_app_info_launch_default_for_uri(uri, nullptr, &err);
  g_free(uri);

  if (!ok) {
    if (errorOut) {
      *errorOut = err && err->message ? err->message : "Could not launch default application";
    }
    if (err) g_error_free(err);
    return false;
  }
  return true;
}

std::vector<AppChoice> listAppsForMime(const std::string& mimeType) {
  std::vector<AppChoice> out;
  if (mimeType.empty()) return out;

  std::string defId;
  if (GAppInfo* def = g_app_info_get_default_for_type(mimeType.c_str(), FALSE)) {
    if (const char* id = g_app_info_get_id(def)) defId = id;
    g_object_unref(def);
  }

  std::set<std::string> seen;
  GList* apps = g_app_info_get_all_for_type(mimeType.c_str());
  for (GList* l = apps; l != nullptr; l = l->next) {
    auto* info = G_APP_INFO(l->data);
    if (!info || !g_app_info_should_show(info)) continue;
    const char* id = g_app_info_get_id(info);
    const char* name = g_app_info_get_display_name(info);
    if (!id || !name || !*id || !*name) continue;
    if (!seen.insert(id).second) continue;

    AppChoice ch;
    ch.id = id;
    ch.name = name;
    ch.isDefault = (ch.id == defId);
    out.push_back(std::move(ch));
  }
  g_list_free_full(apps, g_object_unref);
  return out;
}

std::vector<AppChoice> listAllInstalledApps() {
  std::vector<AppChoice> out;
  std::set<std::string> seen;
  GList* apps = g_app_info_get_all();
  for (GList* l = apps; l != nullptr; l = l->next) {
    auto* info = G_APP_INFO(l->data);
    if (!info || !g_app_info_should_show(info)) continue;
    const char* id = g_app_info_get_id(info);
    const char* name = g_app_info_get_display_name(info);
    if (!id || !name || !*id || !*name) continue;
    if (!seen.insert(id).second) continue;
    out.push_back(AppChoice{id, name, false});
  }
  g_list_free_full(apps, g_object_unref);
  std::sort(out.begin(), out.end(), [](const AppChoice& a, const AppChoice& b) {
    return g_ascii_strcasecmp(a.name.c_str(), b.name.c_str()) < 0;
  });
  return out;
}

bool launchPathsWithAppId(const std::string& appId, const std::vector<std::string>& paths,
                          std::string* errorOut) {
  if (appId.empty() || paths.empty()) return false;
  GDesktopAppInfo* dinfo = g_desktop_app_info_new(appId.c_str());
  if (!dinfo) {
    if (errorOut) *errorOut = "Application not found: " + appId;
    return false;
  }

  GList* files = nullptr;
  for (const std::string& p : paths) {
    files = g_list_append(files, g_file_new_for_path(p.c_str()));
  }

  GError* err = nullptr;
  const gboolean ok = g_app_info_launch(G_APP_INFO(dinfo), files, nullptr, &err);
  g_list_free_full(files, g_object_unref);
  g_object_unref(dinfo);

  if (!ok) {
    if (errorOut) *errorOut = err && err->message ? err->message : "Could not launch application";
    if (err) g_error_free(err);
    return false;
  }
  return true;
}

bool setDefaultAppForMime(const std::string& appId, const std::string& mimeType,
                          std::string* errorOut) {
  if (appId.empty() || mimeType.empty()) return false;
  GDesktopAppInfo* dinfo = g_desktop_app_info_new(appId.c_str());
  if (!dinfo) {
    if (errorOut) *errorOut = "Application not found: " + appId;
    return false;
  }
  GError* err = nullptr;
  const gboolean ok = g_app_info_set_as_default_for_type(G_APP_INFO(dinfo), mimeType.c_str(), &err);
  g_object_unref(dinfo);
  if (!ok) {
    if (errorOut) *errorOut = err && err->message ? err->message : "Could not set default application";
    if (err) g_error_free(err);
    return false;
  }
  return true;
}

std::vector<TrashItem> listTrashItems() {
  std::vector<TrashItem> out;
  GFile* root = g_file_new_for_uri("trash:///");
  if (!root) return out;

  static constexpr const char* kAttrs =
      G_FILE_ATTRIBUTE_STANDARD_NAME ","
      G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME ","
      G_FILE_ATTRIBUTE_STANDARD_TYPE ","
      G_FILE_ATTRIBUTE_STANDARD_IS_SYMLINK ","
      G_FILE_ATTRIBUTE_STANDARD_SIZE ","
      G_FILE_ATTRIBUTE_STANDARD_CONTENT_TYPE ","
      G_FILE_ATTRIBUTE_TIME_MODIFIED ","
      G_FILE_ATTRIBUTE_TRASH_ORIG_PATH ","
      G_FILE_ATTRIBUTE_TRASH_DELETION_DATE;

  GFileEnumerator* en = g_file_enumerate_children(root, kAttrs, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, nullptr, nullptr);
  if (en) {
    while (GFileInfo* info = g_file_enumerator_next_file(en, nullptr, nullptr)) {
      GFile* child = g_file_enumerator_get_child(en, info);
      if (child) {
        TrashItem it;
        it.uri = takeStr(g_file_get_uri(child));
        it.localPath = takeStr(g_file_get_path(child));
        if (const char* dn = g_file_info_get_display_name(info)) it.displayName = dn;
        else if (const char* nm = g_file_info_get_name(info)) it.displayName = nm;
        if (const char* op = g_file_info_get_attribute_byte_string(info, G_FILE_ATTRIBUTE_TRASH_ORIG_PATH)) {
          it.origPath = op;
        }
        if (const char* dd = g_file_info_get_attribute_string(info, G_FILE_ATTRIBUTE_TRASH_DELETION_DATE)) {
          it.deletionDate = dd;
        }
        if (const char* ct = g_file_info_get_content_type(info)) it.mimeType = ct;
        const GFileType ft = g_file_info_get_file_type(info);
        it.isDir = (ft == G_FILE_TYPE_DIRECTORY);
        it.isSymlink = g_file_info_get_is_symlink(info) != FALSE;
        it.sizeBytes = static_cast<std::int64_t>(g_file_info_get_size(info));
        if (GDateTime* dt = g_file_info_get_deletion_date(info)) {
          it.modifiedMs = static_cast<std::int64_t>(g_date_time_to_unix(dt)) * 1000LL;
          g_date_time_unref(dt);
        } else {
          it.modifiedMs = static_cast<std::int64_t>(g_file_info_get_attribute_uint64(info, G_FILE_ATTRIBUTE_TIME_MODIFIED)) * 1000LL;
        }
        g_object_unref(child);
        if (!it.uri.empty()) out.push_back(std::move(it));
      }
      g_object_unref(info);
    }
    g_file_enumerator_close(en, nullptr, nullptr);
    g_object_unref(en);
  }
  g_object_unref(root);
  return out;
}

bool restoreTrashUri(const std::string& trashUri, std::string* restoredPathOut, std::string* errorOut) {
  if (trashUri.empty()) return false;
  GFile* src = g_file_new_for_uri(trashUri.c_str());
  if (!src) return false;

  GError* err = nullptr;
  GFileInfo* info = g_file_query_info(src, G_FILE_ATTRIBUTE_TRASH_ORIG_PATH "," G_FILE_ATTRIBUTE_STANDARD_DISPLAY_NAME,
                                      G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, nullptr, &err);
  if (!info) {
    if (err) {
      if (errorOut && err->message) *errorOut = err->message;
      g_error_free(err);
    }
    g_object_unref(src);
    return false;
  }

  std::string orig;
  if (const char* op = g_file_info_get_attribute_byte_string(info, G_FILE_ATTRIBUTE_TRASH_ORIG_PATH)) {
    orig = op;
  }
  if (orig.empty()) {
    const char* home = g_get_home_dir();
    const char* dn = g_file_info_get_display_name(info);
    orig = std::string(home ? home : "/tmp") + "/" + (dn ? dn : "restored");
  }
  g_object_unref(info);

  std::filesystem::path dstPath(orig);
  std::error_code ec;
  std::filesystem::create_directories(dstPath.parent_path(), ec);
  if (std::filesystem::exists(dstPath, ec) || std::filesystem::is_symlink(dstPath, ec)) {
    const std::string stem = dstPath.stem().string();
    const std::string ext = dstPath.extension().string();
    for (int n = 1; n < 1000; ++n) {
      auto cand = dstPath.parent_path() / (stem + " (Restored " + std::to_string(n) + ")" + ext);
      if (!std::filesystem::exists(cand, ec) && !std::filesystem::is_symlink(cand, ec)) {
        dstPath = cand;
        break;
      }
    }
  }

  GFile* dst = g_file_new_for_path(dstPath.c_str());
  const gboolean ok = g_file_move(src, dst,
                                  static_cast<GFileCopyFlags>(G_FILE_COPY_NOFOLLOW_SYMLINKS | G_FILE_COPY_ALL_METADATA),
                                  nullptr, nullptr, nullptr, &err);
  g_object_unref(dst);
  g_object_unref(src);

  if (!ok) {
    if (err) {
      if (errorOut && err->message) *errorOut = err->message;
      g_error_free(err);
    }
    return false;
  }
  if (restoredPathOut) *restoredPathOut = dstPath.string();
  return true;
}

bool deleteTrashUri(const std::string& trashUri, std::string* errorOut) {
  if (trashUri.empty()) return false;
  GFile* file = g_file_new_for_uri(trashUri.c_str());
  if (!file) return false;
  const bool ok = deleteGFileRecursive(file, errorOut);
  g_object_unref(file);
  return ok;
}

bool emptyAllTrash(std::string* errorOut) {
  GFile* root = g_file_new_for_uri("trash:///");
  if (!root) return false;
  bool allOk = true;
  GFileEnumerator* en = g_file_enumerate_children(root, G_FILE_ATTRIBUTE_STANDARD_NAME,
                                                  G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, nullptr, nullptr);
  if (en) {
    while (GFileInfo* info = g_file_enumerator_next_file(en, nullptr, nullptr)) {
      GFile* child = g_file_enumerator_get_child(en, info);
      if (child) {
        if (!deleteGFileRecursive(child, errorOut)) allOk = false;
        g_object_unref(child);
      }
      g_object_unref(info);
    }
    g_file_enumerator_close(en, nullptr, nullptr);
    g_object_unref(en);
  }
  g_object_unref(root);
  return allOk;
}

int getTrashItemCount() {
  GFile* root = g_file_new_for_uri("trash:///");
  if (!root) return 0;
  int count = 0;
  if (GFileInfo* info = g_file_query_info(root, G_FILE_ATTRIBUTE_TRASH_ITEM_COUNT,
                                          G_FILE_QUERY_INFO_NONE, nullptr, nullptr)) {
    count = static_cast<int>(g_file_info_get_attribute_uint32(info, G_FILE_ATTRIBUTE_TRASH_ITEM_COUNT));
    g_object_unref(info);
  }
  g_object_unref(root);
  return count;
}

} // namespace lerp::files::gio
