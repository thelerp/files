#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace lerp::files::gio {

struct AppChoice {
  std::string id;   // desktop id (e.g. "org.lerp.TextEditor.desktop")
  std::string name; // display name (e.g. "Text Editor")
  bool isDefault = false;
};

struct TrashItem {
  std::string uri;          // e.g. "trash:///foo.txt" (works across Home AND external USB .Trash-1000!)
  std::string localPath;    // resolved backing local path if available
  std::string displayName;  // human filename
  std::string origPath;     // original path from G_FILE_ATTRIBUTE_TRASH_ORIG_PATH
  std::string deletionDate; // ISO timestamp from G_FILE_ATTRIBUTE_TRASH_DELETION_DATE
  std::string mimeType;
  bool isDir = false;
  bool isSymlink = false;
  std::int64_t sizeBytes = 0;
  std::int64_t modifiedMs = 0;
};

bool trashPath(const std::string& path, std::string* errorOut = nullptr);
bool launchPath(const std::string& path, std::string* errorOut = nullptr);

// Queries real installed applications registered for `mimeType` via GIO.
std::vector<AppChoice> listAppsForMime(const std::string& mimeType);

// Queries ALL visible installed desktop applications via GIO (for "Other Application…" picker).
std::vector<AppChoice> listAllInstalledApps();

// Launches one or more local paths with a specific desktop application id.
bool launchPathsWithAppId(const std::string& appId, const std::vector<std::string>& paths,
                          std::string* errorOut = nullptr);

// Sets the default application for `mimeType` via GIO mimeapps.list.
bool setDefaultAppForMime(const std::string& appId, const std::string& mimeType,
                          std::string* errorOut = nullptr);

// Real GIO trash:/// support covering Home AND all mounted external USB drives (.Trash-<uid>).
std::vector<TrashItem> listTrashItems();
bool restoreTrashUri(const std::string& trashUri, std::string* restoredPathOut = nullptr,
                     std::string* errorOut = nullptr);
bool deleteTrashUri(const std::string& trashUri, std::string* errorOut = nullptr);
bool emptyAllTrash(std::string* errorOut = nullptr);
int getTrashItemCount();

} // namespace lerp::files::gio
