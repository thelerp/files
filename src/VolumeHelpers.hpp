#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace lerp::files {

struct DriveInfo {
  std::string id;         // unique key (UUID, mount path, unix device, or name)
  std::string driveKey;   // parent drive identifier (to detect multi-partition drives)
  std::string name;       // display label (e.g. "File System", "USB Drive", "SATA")
  std::string mountPath;  // local filesystem mount point (empty if unmounted)
  std::string unixDevice; // e.g. /dev/sdb1 (if available)
  bool mounted = false;
  bool removable = false;
  bool canMount = false;
  bool canUnmount = false;
  bool canEject = false;
  bool canStop = false;   // safely power-off / detach USB HDD
  std::int64_t bytesTotal = 0;
  std::int64_t bytesUsed = 0;
};

struct VolumeOpCallbacks {
  // Called on the main thread when a LUKS / SMB / SFTP mount needs a passphrase.
  // Call `reply(true, password)` to submit or `reply(false, "")` to cancel.
  std::function<void(const std::string& message,
                     std::function<void(bool accepted, const std::string& password)> reply)> askPassword;
  // Called on the main thread while Linux flushes dirty writeback buffers to a USB drive.
  std::function<void(const std::string& message)> onUnmountProgress;
  // Called on the main thread when open apps are holding a drive busy on unmount/eject.
  std::function<void(const std::string& message, const std::vector<std::string>& processes)> onBusyProcesses;
};

// MUST be called on the main GLib/Qt GUI thread (GVolumeMonitor is main-context affine).
// Fast in-memory query of "/" plus all GIO GVolumeMonitor volumes AND standalone mounts.
std::vector<DriveInfo> listSystemDrivesMainThread();

// Thread-safe helper (uses only statvfs on local mountPath strings, zero GLib calls).
void fillDriveCapacities(std::vector<DriveInfo>& drives);

// True non-blocking GIO async operations initiated on the main GLib/Qt GUI thread.
// Callbacks always fire on the main thread when UDisks2 / GVFS completes.
void mountSystemDriveAsync(const std::string& volumeId,
                           std::function<void(bool ok, std::string mountPathOrError)> onDone,
                           VolumeOpCallbacks cbs = {});

void unmountSystemDriveAsync(const std::string& volumeId,
                             std::function<void(bool ok, std::string error)> onDone,
                             VolumeOpCallbacks cbs = {});

void ejectSystemDriveAsync(const std::string& volumeId,
                           std::function<void(bool ok, std::string error)> onDone,
                           VolumeOpCallbacks cbs = {});

// Live GIO GVolumeMonitor watcher hooked onto the process GLib main loop (Qt uses QEventDispatcherGlib).
class VolumeWatcher final {
public:
  explicit VolumeWatcher(std::function<void()> onChanged);
  ~VolumeWatcher();

  VolumeWatcher(const VolumeWatcher&) = delete;
  VolumeWatcher& operator=(const VolumeWatcher&) = delete;

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace lerp::files
