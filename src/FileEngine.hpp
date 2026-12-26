#pragma once

#include "FileTypes.h"
#include "fs/archive_type.h"
#include "fs/directory_entries.h"
#include "fs/directory_session.h"
#include "fs/drive_monitor.h"
#include "fs/location.h"
#include "operations/archive_service.h"
#include "operations/batch_rename_service.h"
#include "operations/create_service.h"
#include "operations/empty_trash_service.h"
#include "operations/permission_service.h"
#include "operations/rename_service.h"
#include "operations/restore_service.h"
#include "operations/template_catalog.h"
#include "operations/transfer_service.h"
#include "operations/trash_service.h"

#include <QString>
#include <QStringList>
#include <QVector>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <variant>
#include <vector>

namespace lerp::files {

enum class EngineToastTone { Neutral, Success, Warning, Danger };

struct JobActivityView {
  std::uint64_t id = 0;
  QString title;
  QString detail;
  QString report;
  double fraction = 0.0;
  bool active = false;
  bool pausable = false;
  bool paused = false;
  bool cancellable = false;
  bool retryable = false;
  bool failed = false;
  bool succeeded = false;
};

// Qt-safe mirror of luciole::MountPrompt (keeps <gio/gio.h> out of Qt headers).
struct MountPromptView {
  std::uint64_t id = 0;
  QString message;
  QString user;
  QString domain;
  QStringList choices;
  bool isPassword = true;
  bool needUsername = false;
  bool needDomain = false;
  bool needPassword = true;
  bool allowAnonymous = false;
};

struct MountAnswerInput {
  QString user;
  QString domain;
  QString password;
  bool anonymous = false;
  int choiceIndex = -1;
};

struct FileEngineCallbacks {
  std::function<void(bool active, bool pausable, bool paused, QString label, double fraction, int activeCount)>
      onProgress;
  std::function<void()> onJobsChanged;
  std::function<void()> onDrivesChanged;
  std::function<void(luciole::TransferConflict conflict, bool allowReplace,
                     std::function<void(luciole::TransferConflictChoice, bool applyAll)> resolve)>
      onConflict;
  std::function<void(luciole::ArchivePasswordRequest req,
                     std::function<void(std::optional<QString>)> resolve)>
      onPasswordRequest;
  std::function<void(std::shared_ptr<const luciole::ArchiveLinkRequest> req,
                     std::function<void(std::optional<luciole::ArchiveLinkChoice>)> resolve)>
      onArchiveLinkRequest;
  std::function<void(MountPromptView prompt,
                     std::function<void(std::optional<MountAnswerInput>)> resolve)>
      onMountPrompt;
  std::function<void(QString message, EngineToastTone tone, int durationMs, QString actionLabel,
                     std::function<void()> actionCb)>
      onToast;
  std::function<void(QString selectPath)> onReloadNeeded;
  std::function<void(std::vector<luciole::DirectoryEntry> candidates, QString errMsg)> onTrashlessFallback;
};

// Native C++23 multi-job facade over lerp-files-engine (fd-pinned POSIX/GIO/libarchive/libacl/DriveMonitor).
// All callbacks are delivered on the Qt/GLib main thread via QEventDispatcherGlib.
class FileEngine final {
public:
  explicit FileEngine(FileEngineCallbacks callbacks);
  ~FileEngine();

  FileEngine(const FileEngine&) = delete;
  FileEngine& operator=(const FileEngine&) = delete;

  // Path <-> Engine Location / DirectoryEntry / FileEntry helpers
  static bool isUriLocation(const QString& pathOrUri);
  static luciole::Location locationFromLocalPath(const QString& path);
  static luciole::Location locationFromPathOrUri(const QString& pathOrUri);
  static QString localPathFromLocation(const luciole::Location& loc);
  static QString displayPathFromLocation(const luciole::Location& loc);
  static luciole::DirectoryEntry makeNativeEntry(const QString& path);
  static luciole::DirectoryEntry makeEntryForPathOrUri(const QString& pathOrUri, const QString& displayName = {},
                                                       const QString& origPath = {}, bool isDir = false,
                                                       bool isSymlink = false);
  static luciole::DirectoryEntry makeTrashEntry(const QString& trashUri, const QString& displayName,
                                                const QString& origPath, bool isDir, bool isSymlink);
  static std::optional<luciole::ArchiveFormat> archiveFormatForName(const QString& fileName);
  static FileEntry toFileEntry(const luciole::DirectoryEntry& e);
  static QVector<FileEntry> toFileEntries(const luciole::DirectoryEntries& entries, bool showHidden);

  // Drives & Remote Mounts (backed by luciole::DriveMonitor + LocationMount)
  void startDriveMonitor();
  const std::vector<luciole::Drive>& drives() const;
  const luciole::Drive* findDrive(const std::string& key) const;
  void refreshDriveUsage(luciole::DriveUsageScope scope = luciole::DriveUsageScope::All);
  void mountDrive(const std::string& key, std::function<void(bool ok, QString mountedLoc, QString err)> done);
  void removeDrive(const std::string& key,
                   std::function<void(luciole::DriveRemoveResult res)> done);
  void mountLocation(const QString& uriOrPath,
                     std::function<void(bool ok, QString mountedLoc, QString err)> done);

  // Multi-job file operations
  void startTransfer(const std::vector<QString>& sources, const QString& destDir, bool isMove);
  void trashPaths(const std::vector<QString>& paths);
  void restoreTrashEntries(std::vector<luciole::DirectoryEntry> entries);
  void emptyTrash();
  void permanentDeleteEntries(std::vector<luciole::DirectoryEntry> entries);
  void renameSingle(const QString& oldPath, const QString& newName);
  void createFolder(const QString& parentDir, const QString& name);
  void createEmptyFile(const QString& parentDir, const QString& name);
  void createFromTemplate(const QString& parentDir, luciole::DocumentTemplate tpl, const QString& name);
  void createSymlinks(const QString& parentDir, const std::vector<QString>& sources);
  void extractArchive(const QString& archivePath, const QString& destParent,
                      std::vector<std::string> selected = {});
  void compressItems(const std::vector<QString>& sources, const QString& archiveFilePath,
                     luciole::ArchiveFormat format, const QString& password = {});
  void setExecutableBit(const QString& path, bool executable, std::function<void(bool ok, QString err)> done);
  void loadTemplates(std::function<void(luciole::TemplateListing)> done);

  // Proof-based Undo / Redo (verifies inode & revision before reversing)
  void recordBatchRenameReceipt(std::shared_ptr<const luciole::BatchRenameReceipt> receipt);
  void clearTrashHistory();
  bool canUndo() const;
  bool canRedo() const;
  void undo();
  void redo();

  // Multi-job activity & controls (operations popover)
  std::vector<JobActivityView> jobActivities() const;
  int activeJobCount() const;
  void cancelJob(std::uint64_t id);
  void togglePauseJob(std::uint64_t id);
  void retryFailedJob(std::uint64_t id);
  void clearFinishedJobs();
  void cancelActive();
  void togglePauseActive();

  bool busy() const;
  bool cleanupPendingOnMount(const QString& mountPath) const;
  void cancelJobsTouchingMount(const QString& mountPath);
  void shutdown();

private:
  struct JobRecord;
  struct MountImpl;

  using HistoryReceipt = std::variant<
      std::shared_ptr<const luciole::MoveReceipt>,
      std::shared_ptr<const luciole::CopyReceipt>,
      std::shared_ptr<const luciole::TrashReceipt>,
      std::shared_ptr<const luciole::RenameReceipt>,
      std::shared_ptr<const luciole::BatchRenameReceipt>,
      std::shared_ptr<const luciole::CreateReceipt>>;

  struct HistorySlot {
    HistoryReceipt receipt;
    bool isRedo = false;
  };

  std::shared_ptr<JobRecord> addJob(QString title);
  static void updateTransferJobFields(JobRecord& job, const luciole::TransferService& svc, bool isMove);
  void trimFinishedJobs();
  void syncJobSummary();
  void pushHistory(HistoryReceipt receipt);
  void replaySlot(HistorySlot slot, bool isRedo);
  void notifyToast(const QString& msg, EngineToastTone tone, int durationMs = 2800,
                   const QString& actionLabel = {}, std::function<void()> actionCb = {});
  void notifyReload(const QString& selectPath = {});
  void showConflictOnce(std::uint64_t conflictId, const luciole::TransferConflict& conflict, bool allowReplace,
                        std::function<void(luciole::TransferConflictChoice, bool)> resolver);
  void showPasswordOnce(std::uint64_t reqId, const luciole::ArchivePasswordRequest& req,
                        std::function<void(std::optional<QString>)> resolver);
  void showArchiveLinksOnce(std::uint64_t reqId, const std::shared_ptr<const luciole::ArchiveLinkRequest>& req,
                            std::function<void(std::optional<luciole::ArchiveLinkChoice>)> resolver);
  void attachMountPromptHandler();

  FileEngineCallbacks m_cb;
  std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);

  std::uint64_t m_nextJobId = 1;
  std::vector<std::shared_ptr<JobRecord>> m_jobs;
  std::shared_ptr<luciole::PermissionService> m_perm;
  std::unique_ptr<luciole::TemplateCatalog> m_templates;
  std::unique_ptr<luciole::DriveMonitor> m_driveMonitor;
  std::unique_ptr<MountImpl> m_mount;

  std::uint64_t m_shownConflictId = 0;
  std::uint64_t m_shownPasswordId = 0;
  std::uint64_t m_shownLinkRequestId = 0;
  std::uint64_t m_shownMountPromptId = 0;

  std::vector<HistorySlot> m_undoStack;
  std::vector<HistorySlot> m_redoStack;
};

} // namespace lerp::files
