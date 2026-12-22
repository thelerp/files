#include "VolumeHelpers.hpp"

// Keep GLib/GIO isolated from Qt headers to avoid signals/slots macro collisions.
#include <gio/gio.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <fstream>
#include <set>

namespace lerp::files {

namespace {

std::string takeGChar(char* s) {
  if (!s) return {};
  std::string out(s);
  g_free(s);
  return out;
}

bool isSystemSkipMount(const std::string& mp) {
  if (mp == "/" || mp == "/boot" || mp == "/boot/efi" || mp == "/efi" || mp == "/home") return true;
  if (mp.rfind("/proc", 0) == 0 || mp.rfind("/sys", 0) == 0 || mp.rfind("/dev", 0) == 0 ||
      mp.rfind("/snap/", 0) == 0 || mp.rfind("/tmp/.mount_", 0) == 0) {
    return true;
  }
  return false;
}

std::string mountLocalPath(GMount* m) {
  if (!m) return {};
  if (GFile* defLoc = g_mount_get_default_location(m)) {
    std::string p = takeGChar(g_file_get_path(defLoc));
    g_object_unref(defLoc);
    if (!p.empty()) return p;
  }
  if (GFile* rootFile = g_mount_get_root(m)) {
    std::string p = takeGChar(g_file_get_path(rootFile));
    g_object_unref(rootFile);
    return p;
  }
  return {};
}

std::string volumeKey(GVolume* vol, const std::string& name) {
  const std::string uuid = takeGChar(g_volume_get_identifier(vol, G_VOLUME_IDENTIFIER_KIND_UUID));
  if (!uuid.empty()) return uuid;
  const std::string unixDev = takeGChar(g_volume_get_identifier(vol, G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE));
  if (!unixDev.empty()) return unixDev;
  return name;
}

std::string procNameForPid(GPid pid) {
  std::ifstream f("/proc/" + std::to_string(static_cast<long>(pid)) + "/comm");
  std::string name;
  if (std::getline(f, name) && !name.empty()) return name;
  return "PID " + std::to_string(static_cast<long>(pid));
}

bool isSilentGioError(GError* err) {
  if (!err) return false;
  return g_error_matches(err, G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED) ||
         g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

struct MountOpBridge {
  VolumeOpCallbacks cbs;
  std::string busySummary;
};

// RAII once-guard for GMountOperation*: guarantees g_mount_operation_reply + g_object_unref
// are called exactly once even if the password dialog is dismissed or window closes without replying.
struct MountOpReplyGuard {
  GMountOperation* op = nullptr;
  bool replied = false;

  explicit MountOpReplyGuard(GMountOperation* o) : op(o ? G_MOUNT_OPERATION(g_object_ref(o)) : nullptr) {}

  void reply(bool accepted, const std::string& password) {
    if (replied || !op) return;
    replied = true;
    if (accepted) {
      g_mount_operation_set_password(op, password.c_str());
      g_mount_operation_reply(op, G_MOUNT_OPERATION_HANDLED);
    } else {
      g_mount_operation_reply(op, G_MOUNT_OPERATION_ABORTED);
    }
    g_object_unref(op);
    op = nullptr;
  }

  ~MountOpReplyGuard() {
    if (op) {
      if (!replied) {
        replied = true;
        g_mount_operation_reply(op, G_MOUNT_OPERATION_ABORTED);
      }
      g_object_unref(op);
      op = nullptr;
    }
  }

  MountOpReplyGuard(const MountOpReplyGuard&) = delete;
  MountOpReplyGuard& operator=(const MountOpReplyGuard&) = delete;
};

GMountOperation* createConfiguredMountOp(VolumeOpCallbacks cbs, std::shared_ptr<MountOpBridge>* outBridge = nullptr) {
  GMountOperation* op = g_mount_operation_new();
  g_mount_operation_set_password_save(op, G_PASSWORD_SAVE_FOR_SESSION);
  auto bridge = std::make_shared<MountOpBridge>(MountOpBridge{std::move(cbs), {}});
  if (outBridge) *outBridge = bridge;

  auto* holder = new std::shared_ptr<MountOpBridge>(bridge);
  g_object_set_data_full(G_OBJECT(op), "lerp-mount-op-bridge", holder,
                         [](gpointer p) { delete static_cast<std::shared_ptr<MountOpBridge>*>(p); });

  g_signal_connect(
      op, "ask-password",
      G_CALLBACK(+[](GMountOperation* op, const char* message, const char*, const char*,
                     GAskPasswordFlags, gpointer userData) {
        auto* b = static_cast<std::shared_ptr<MountOpBridge>*>(userData);
        if (!b || !(*b) || !(*b)->cbs.askPassword) {
          g_mount_operation_reply(op, G_MOUNT_OPERATION_UNHANDLED);
          return;
        }
        auto guard = std::make_shared<MountOpReplyGuard>(op);
        (*b)->cbs.askPassword(message ? std::string(message) : std::string("Enter password to unlock device"),
                              [guard](bool accepted, const std::string& password) {
                                guard->reply(accepted, password);
                              });
      }),
      holder);

  g_signal_connect(
      op, "show-unmount-progress",
      G_CALLBACK(+[](GMountOperation*, const char* message, gint64, gint64, gpointer userData) {
        auto* b = static_cast<std::shared_ptr<MountOpBridge>*>(userData);
        if (b && (*b) && (*b)->cbs.onUnmountProgress && message && *message) {
          (*b)->cbs.onUnmountProgress(std::string(message));
        }
      }),
      holder);

  g_signal_connect(
      op, "show-processes",
      G_CALLBACK(+[](GMountOperation* op, const char* message, GArray* processes, const char**, gpointer userData) {
        auto* b = static_cast<std::shared_ptr<MountOpBridge>*>(userData);
        std::vector<std::string> names;
        if (processes) {
          for (guint i = 0; i < processes->len; ++i) {
            const GPid pid = g_array_index(processes, GPid, i);
            names.push_back(procNameForPid(pid));
          }
        }
        if (b && (*b)) {
          std::string summary = message && *message ? std::string(message) : std::string("Device is busy");
          if (!names.empty()) {
            summary += " (";
            for (std::size_t i = 0; i < std::min<std::size_t>(names.size(), 3); ++i) {
              if (i > 0) summary += ", ";
              summary += names[i];
            }
            summary += ")";
          }
          (*b)->busySummary = summary;
          if ((*b)->cbs.onBusyProcesses) {
            (*b)->cbs.onBusyProcesses(summary, names);
          }
        }
        // Abort cleanly without force-killing user processes; caller reports the exact busy apps.
        g_mount_operation_reply(op, G_MOUNT_OPERATION_ABORTED);
      }),
      holder);

  return op;
}

struct OpCallbackCtx {
  GMountOperation* op = nullptr;
  std::shared_ptr<MountOpBridge> bridge;
  std::function<void(bool, std::string)> cb;
  ~OpCallbackCtx() {
    if (op) g_object_unref(op);
  }
};

struct VolumeLookup {
  GVolume* vol = nullptr;
  GMount* mount = nullptr;
  GDrive* drive = nullptr;

  VolumeLookup() = default;
  VolumeLookup(const VolumeLookup&) = delete;
  VolumeLookup& operator=(const VolumeLookup&) = delete;
  VolumeLookup(VolumeLookup&& o) noexcept : vol(o.vol), mount(o.mount), drive(o.drive) {
    o.vol = nullptr;
    o.mount = nullptr;
    o.drive = nullptr;
  }
  VolumeLookup& operator=(VolumeLookup&& o) noexcept {
    if (this != &o) {
      reset();
      vol = o.vol;
      mount = o.mount;
      drive = o.drive;
      o.vol = nullptr;
      o.mount = nullptr;
      o.drive = nullptr;
    }
    return *this;
  }
  void reset() {
    if (vol) { g_object_unref(vol); vol = nullptr; }
    if (mount) { g_object_unref(mount); mount = nullptr; }
    if (drive) { g_object_unref(drive); drive = nullptr; }
  }
  ~VolumeLookup() { reset(); }
};

VolumeLookup findVolumeOrMount(GVolumeMonitor* mon, const std::string& volumeId, bool matchMountsFallback) {
  VolumeLookup out;
  if (!mon) return out;

  GList* vols = g_volume_monitor_get_volumes(mon);
  for (GList* l = vols; l != nullptr; l = l->next) {
    auto* vol = G_VOLUME(l->data);
    if (!vol) continue;
    const std::string name = takeGChar(g_volume_get_name(vol));
    const std::string id = volumeKey(vol, name);
    GMount* m = g_volume_get_mount(vol);
    const std::string mp = m ? mountLocalPath(m) : std::string();
    if (id == volumeId || name == volumeId || (matchMountsFallback && !mp.empty() && mp == volumeId)) {
      out.vol = G_VOLUME(g_object_ref(vol));
      out.mount = m;
      out.drive = g_volume_get_drive(vol);
      break;
    }
    if (m) g_object_unref(m);
  }
  g_list_free_full(vols, g_object_unref);

  if (matchMountsFallback && !out.vol && !out.mount) {
    GList* mounts = g_volume_monitor_get_mounts(mon);
    for (GList* l = mounts; l != nullptr; l = l->next) {
      auto* m = G_MOUNT(l->data);
      if (!m) continue;
      const std::string mp = mountLocalPath(m);
      const std::string name = takeGChar(g_mount_get_name(m));
      if (mp == volumeId || name == volumeId) {
        out.mount = G_MOUNT(g_object_ref(m));
        out.drive = g_mount_get_drive(m);
        break;
      }
    }
    g_list_free_full(mounts, g_object_unref);
  }
  return out;
}

std::string resolveOpError(GError* err, const std::shared_ptr<MountOpBridge>& bridge) {
  if (bridge && !bridge->busySummary.empty()) return bridge->busySummary;
  if (!err || isSilentGioError(err)) return {};
  return err->message ? std::string(err->message) : std::string();
}

void startUnmountMount(GMount* m, std::function<void(bool, std::string)> onDone, VolumeOpCallbacks cbs) {
  std::shared_ptr<MountOpBridge> bridge;
  GMountOperation* op = createConfiguredMountOp(std::move(cbs), &bridge);
  auto* ctx = new OpCallbackCtx{op, std::move(bridge), std::move(onDone)};
  g_mount_unmount_with_operation(
      m, G_MOUNT_UNMOUNT_NONE, ctx->op, nullptr,
      [](GObject* source, GAsyncResult* res, gpointer userData) {
        std::unique_ptr<OpCallbackCtx> ctx(static_cast<OpCallbackCtx*>(userData));
        GError* err = nullptr;
        const bool ok = g_mount_unmount_with_operation_finish(G_MOUNT(source), res, &err) != FALSE;
        std::string msg = ok ? std::string() : resolveOpError(err, ctx->bridge);
        if (err) g_error_free(err);
        if (ctx->cb) ctx->cb(ok, std::move(msg));
      },
      ctx);
}

void startEjectMount(GMount* m, std::function<void(bool, std::string)> onDone, VolumeOpCallbacks cbs) {
  if (!g_mount_can_eject(m)) {
    startUnmountMount(m, std::move(onDone), std::move(cbs));
    return;
  }
  std::shared_ptr<MountOpBridge> bridge;
  GMountOperation* op = createConfiguredMountOp(std::move(cbs), &bridge);
  auto* ctx = new OpCallbackCtx{op, std::move(bridge), std::move(onDone)};
  g_mount_eject_with_operation(
      m, G_MOUNT_UNMOUNT_NONE, ctx->op, nullptr,
      [](GObject* source, GAsyncResult* res, gpointer userData) {
        std::unique_ptr<OpCallbackCtx> ctx(static_cast<OpCallbackCtx*>(userData));
        GError* err = nullptr;
        const bool ok = g_mount_eject_with_operation_finish(G_MOUNT(source), res, &err) != FALSE;
        std::string msg = ok ? std::string() : resolveOpError(err, ctx->bridge);
        if (err) g_error_free(err);
        if (ctx->cb) ctx->cb(ok, std::move(msg));
      },
      ctx);
}

void startEjectDrive(GDrive* gd, std::function<void(bool, std::string)> onDone, VolumeOpCallbacks cbs) {
  std::shared_ptr<MountOpBridge> bridge;
  GMountOperation* op = createConfiguredMountOp(std::move(cbs), &bridge);
  auto* ctx = new OpCallbackCtx{op, std::move(bridge), std::move(onDone)};
  if (g_drive_can_eject(gd)) {
    g_drive_eject_with_operation(
        gd, G_MOUNT_UNMOUNT_NONE, ctx->op, nullptr,
        [](GObject* source, GAsyncResult* res, gpointer userData) {
          std::unique_ptr<OpCallbackCtx> ctx(static_cast<OpCallbackCtx*>(userData));
          GError* err = nullptr;
          const bool ok = g_drive_eject_with_operation_finish(G_DRIVE(source), res, &err) != FALSE;
          std::string msg = ok ? std::string() : resolveOpError(err, ctx->bridge);
          if (err) g_error_free(err);
          if (ctx->cb) ctx->cb(ok, std::move(msg));
        },
        ctx);
    return;
  }
  if (g_drive_can_stop(gd)) {
    g_drive_stop(
        gd, G_MOUNT_UNMOUNT_NONE, ctx->op, nullptr,
        [](GObject* source, GAsyncResult* res, gpointer userData) {
          std::unique_ptr<OpCallbackCtx> ctx(static_cast<OpCallbackCtx*>(userData));
          GError* err = nullptr;
          const bool ok = g_drive_stop_finish(G_DRIVE(source), res, &err) != FALSE;
          std::string msg = ok ? std::string() : resolveOpError(err, ctx->bridge);
          if (err) g_error_free(err);
          if (ctx->cb) ctx->cb(ok, std::move(msg));
        },
        ctx);
    return;
  }
  delete ctx;
  if (onDone) onDone(false, "Device does not support eject");
}

} // namespace

std::vector<DriveInfo> listSystemDrivesMainThread() {
  std::vector<DriveInfo> result;
  std::set<std::string> seenMounts;
  std::set<std::string> seenIds;

  // 1. Always lead with "/" as "File System".
  {
    DriveInfo root;
    root.id = "/";
    root.name = "File System";
    root.mountPath = "/";
    root.mounted = true;
    result.push_back(std::move(root));
    seenMounts.insert("/");
    seenIds.insert("/");
  }

  GVolumeMonitor* mon = g_volume_monitor_get();
  if (!mon) return result;

  // 2. Discover mounted and unmounted user volumes (USB, SD, SATA, external HDD, LUKS).
  GList* vols = g_volume_monitor_get_volumes(mon);
  for (GList* l = vols; l != nullptr; l = l->next) {
    auto* vol = G_VOLUME(l->data);
    if (!vol) continue;

    std::string name = takeGChar(g_volume_get_name(vol));
    if (name.empty()) continue;

    std::string unixDev = takeGChar(g_volume_get_identifier(vol, G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE));
    std::string mountPath;
    std::string driveKey;
    bool mounted = false;
    bool canMount = g_volume_can_mount(vol) != FALSE;
    bool canUnmount = false;
    bool canEject = g_volume_can_eject(vol) != FALSE;
    bool canStop = false;
    bool removable = false;

    if (GMount* m = g_volume_get_mount(vol)) {
      if (!g_mount_is_shadowed(m)) {
        mountPath = mountLocalPath(m);
        canUnmount = g_mount_can_unmount(m) != FALSE;
        canEject = canEject || (g_mount_can_eject(m) != FALSE);
        mounted = !mountPath.empty();
      }
      g_object_unref(m);
    }

    if (GDrive* gd = g_volume_get_drive(vol)) {
      removable = g_drive_is_removable(gd) != FALSE || g_drive_is_media_removable(gd) != FALSE;
      canEject = canEject || (g_drive_can_eject(gd) != FALSE);
      canStop = g_drive_can_stop(gd) != FALSE;
      driveKey = takeGChar(g_drive_get_identifier(gd, G_DRIVE_IDENTIFIER_KIND_UNIX_DEVICE));
      if (driveKey.empty()) driveKey = takeGChar(g_drive_get_name(gd));
      g_object_unref(gd);
    }

    // Skip unmounted volumes that cannot even be mounted or ejected.
    if (!mounted && !canMount && !canEject && !canStop) continue;
    if (!mountPath.empty() && isSystemSkipMount(mountPath)) continue;
    const std::string id = volumeKey(vol, name);
    if (!mountPath.empty() && !seenMounts.insert(mountPath).second) continue;
    if (!seenIds.insert(id).second) continue;

    DriveInfo d;
    d.id = id;
    d.driveKey = driveKey;
    d.name = name;
    d.mountPath = mountPath;
    d.unixDevice = unixDev;
    d.mounted = mounted;
    d.removable = removable;
    d.canMount = canMount;
    d.canUnmount = canUnmount;
    d.canEject = canEject;
    d.canStop = canStop;
    result.push_back(std::move(d));
  }
  g_list_free_full(vols, g_object_unref);

  // 3. Also discover standalone mounts without a GVolume (MTP phones, SFTP/SMB GVFS, FUSE, ISO).
  GList* mounts = g_volume_monitor_get_mounts(mon);
  for (GList* l = mounts; l != nullptr; l = l->next) {
    auto* m = G_MOUNT(l->data);
    if (!m || g_mount_is_shadowed(m)) continue;
    if (GVolume* v = g_mount_get_volume(m)) {
      g_object_unref(v);
      continue;
    }
    std::string mountPath = mountLocalPath(m);
    if (mountPath.empty() || isSystemSkipMount(mountPath)) continue;
    if (!seenMounts.insert(mountPath).second) continue;

    std::string name = takeGChar(g_mount_get_name(m));
    if (name.empty()) name = mountPath;

    DriveInfo d;
    d.id = mountPath;
    d.name = name;
    d.mountPath = mountPath;
    d.mounted = true;
    d.removable = true;
    d.canUnmount = g_mount_can_unmount(m) != FALSE;
    d.canEject = g_mount_can_eject(m) != FALSE;
    if (GDrive* gd = g_mount_get_drive(m)) {
      d.canEject = d.canEject || (g_drive_can_eject(gd) != FALSE);
      d.canStop = g_drive_can_stop(gd) != FALSE;
      d.driveKey = takeGChar(g_drive_get_identifier(gd, G_DRIVE_IDENTIFIER_KIND_UNIX_DEVICE));
      g_object_unref(gd);
    }
    result.push_back(std::move(d));
  }
  g_list_free_full(mounts, g_object_unref);
  g_object_unref(mon);
  return result;
}

void fillDriveCapacities(std::vector<DriveInfo>& drives) {
  for (auto& d : drives) {
    if (!d.mounted || d.mountPath.empty()) continue;
    // Skip statvfs on gvfs FUSE paths so hung network mounts never stall local/USB drives.
    if (d.mountPath.find("/gvfs/") != std::string::npos) continue;
    struct statvfs st {};
    if (::statvfs(d.mountPath.c_str(), &st) == 0 && st.f_blocks > 0) {
      const std::int64_t frsize = static_cast<std::int64_t>(st.f_frsize > 0 ? st.f_frsize : st.f_bsize);
      d.bytesTotal = static_cast<std::int64_t>(st.f_blocks) * frsize;
      const std::int64_t avail = static_cast<std::int64_t>(st.f_bavail) * frsize;
      d.bytesUsed = std::max<std::int64_t>(0, d.bytesTotal - avail);
    }
  }
}

void mountSystemDriveAsync(const std::string& volumeId,
                           std::function<void(bool ok, std::string mountPathOrError)> onDone,
                           VolumeOpCallbacks cbs) {
  GVolumeMonitor* mon = g_volume_monitor_get();
  if (!mon) {
    if (onDone) onDone(false, "Volume monitor unavailable");
    return;
  }
  VolumeLookup found = findVolumeOrMount(mon, volumeId, /*matchMountsFallback=*/false);
  g_object_unref(mon);

  if (!found.vol) {
    if (onDone) onDone(false, "Device is no longer attached");
    return;
  }

  if (found.mount) {
    std::string mp = mountLocalPath(found.mount);
    if (onDone) onDone(!mp.empty(), mp.empty() ? std::string("Mount point unavailable") : std::move(mp));
    return;
  }

  GVolume* target = G_VOLUME(g_object_ref(found.vol));
  std::shared_ptr<MountOpBridge> bridge;
  GMountOperation* op = createConfiguredMountOp(std::move(cbs), &bridge);
  auto* ctx = new OpCallbackCtx{op, std::move(bridge), std::move(onDone)};
  g_volume_mount(
      target, G_MOUNT_MOUNT_NONE, ctx->op, nullptr,
      [](GObject* source, GAsyncResult* res, gpointer userData) {
        std::unique_ptr<OpCallbackCtx> ctx(static_cast<OpCallbackCtx*>(userData));
        auto* v = G_VOLUME(source);
        GError* err = nullptr;
        std::string out;
        bool ok = false;
        if (g_volume_mount_finish(v, res, &err) ||
            (err && g_error_matches(err, G_IO_ERROR, G_IO_ERROR_ALREADY_MOUNTED))) {
          if (err) {
            g_error_free(err);
            err = nullptr;
          }
          if (GMount* m = g_volume_get_mount(v)) {
            out = mountLocalPath(m);
            g_object_unref(m);
          }
          // Unlocking an encrypted LUKS container succeeds on the encrypted GVolume while the
          // unlocked cleartext filesystem appears on a separate GVolume; treat empty path as ok
          // so the caller refreshes drives cleanly instead of showing a false error toast.
          ok = true;
        } else if (err) {
          if (!isSilentGioError(err) && err->message) out = err->message;
          g_error_free(err);
        }
        g_object_unref(v);
        if (ctx->cb) ctx->cb(ok, std::move(out));
      },
      ctx);
}

void unmountSystemDriveAsync(const std::string& volumeId,
                             std::function<void(bool ok, std::string error)> onDone,
                             VolumeOpCallbacks cbs) {
  GVolumeMonitor* mon = g_volume_monitor_get();
  if (!mon) {
    if (onDone) onDone(false, "Volume monitor unavailable");
    return;
  }
  VolumeLookup found = findVolumeOrMount(mon, volumeId, /*matchMountsFallback=*/true);
  g_object_unref(mon);

  if (!found.mount) {
    if (onDone) onDone(false, "Device is not currently mounted");
    return;
  }

  auto hold = std::make_shared<VolumeLookup>(std::move(found));
  startUnmountMount(
      hold->mount,
      [hold, cb = std::move(onDone)](bool ok, std::string err) {
        if (cb) cb(ok, std::move(err));
      },
      std::move(cbs));
}

void ejectSystemDriveAsync(const std::string& volumeId,
                           std::function<void(bool ok, std::string error)> onDone,
                           VolumeOpCallbacks cbs) {
  GVolumeMonitor* mon = g_volume_monitor_get();
  if (!mon) {
    if (onDone) onDone(false, "Volume monitor unavailable");
    return;
  }
  VolumeLookup found = findVolumeOrMount(mon, volumeId, /*matchMountsFallback=*/true);
  g_object_unref(mon);

  auto hold = std::make_shared<VolumeLookup>(std::move(found));

  if (hold->drive && (g_drive_can_eject(hold->drive) || g_drive_can_stop(hold->drive))) {
    startEjectDrive(
        hold->drive,
        [hold, cb = std::move(onDone)](bool ok, std::string err) {
          if (cb) cb(ok, std::move(err));
        },
        std::move(cbs));
    return;
  }

  if (hold->vol && g_volume_can_eject(hold->vol)) {
    std::shared_ptr<MountOpBridge> bridge;
    GMountOperation* op = createConfiguredMountOp(std::move(cbs), &bridge);
    auto* ctx = new OpCallbackCtx{op, std::move(bridge),
                                  [hold, cb = std::move(onDone)](bool ok, std::string err) {
                                    if (cb) cb(ok, std::move(err));
                                  }};
    g_volume_eject_with_operation(
        hold->vol, G_MOUNT_UNMOUNT_NONE, ctx->op, nullptr,
        [](GObject* source, GAsyncResult* res, gpointer userData) {
          std::unique_ptr<OpCallbackCtx> ctx(static_cast<OpCallbackCtx*>(userData));
          GError* err = nullptr;
          const bool ok = g_volume_eject_with_operation_finish(G_VOLUME(source), res, &err) != FALSE;
          std::string msg = ok ? std::string() : resolveOpError(err, ctx->bridge);
          if (err) g_error_free(err);
          if (ctx->cb) ctx->cb(ok, std::move(msg));
        },
        ctx);
    return;
  }

  if (hold->mount) {
    startEjectMount(
        hold->mount,
        [hold, cb = std::move(onDone)](bool ok, std::string err) {
          if (cb) cb(ok, std::move(err));
        },
        std::move(cbs));
    return;
  }

  if (onDone) onDone(false, "Device is no longer attached");
}

// Live GIO VolumeWatcher (connects directly to Qt's GLib main loop)
struct VolumeWatcher::Impl {
  GVolumeMonitor* mon = nullptr;
  std::function<void()> cb;
  std::vector<gulong> handlers;

  static void onSignal(GVolumeMonitor*, gpointer, gpointer userData) {
    auto* self = static_cast<Impl*>(userData);
    if (self && self->cb) self->cb();
  }
};

VolumeWatcher::VolumeWatcher(std::function<void()> onChanged)
    : m_impl(std::make_unique<Impl>()) {
  m_impl->cb = std::move(onChanged);
  m_impl->mon = g_volume_monitor_get();
  if (!m_impl->mon) return;

  static constexpr const char* kSignals[] = {
      "volume-added",
      "volume-removed",
      "volume-changed",
      "mount-added",
      "mount-removed",
      "mount-changed",
      "drive-connected",
      "drive-disconnected",
      "drive-changed",
  };
  for (const char* sig : kSignals) {
    const gulong hid = g_signal_connect(m_impl->mon, sig, G_CALLBACK(Impl::onSignal), m_impl.get());
    if (hid > 0) m_impl->handlers.push_back(hid);
  }
}

VolumeWatcher::~VolumeWatcher() {
  if (m_impl && m_impl->mon) {
    for (gulong hid : m_impl->handlers) {
      g_signal_handler_disconnect(m_impl->mon, hid);
    }
    g_object_unref(m_impl->mon);
    m_impl->mon = nullptr;
  }
}

} // namespace lerp::files
