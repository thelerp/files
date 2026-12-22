#include "FileEngine.hpp"
#include "FileTypes.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QTemporaryDir>

#include <sys/stat.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>

using namespace lerp::files;

namespace {

void pumpUntil(const std::function<bool()>& done, int timeoutMs = 10000) {
  QElapsedTimer t;
  t.start();
  while (!done()) {
    if (t.elapsed() > timeoutMs) {
      std::fprintf(stderr, "FAIL: pumpUntil timed out after %d ms\n", timeoutMs);
      std::exit(1);
    }
    QCoreApplication::processEvents(QEventLoop::AllEvents, 10);
  }
}

void writeFile(const QString& path, const QByteArray& data) {
  QFile f(path);
  assert(f.open(QIODevice::WriteOnly));
  assert(f.write(data) == data.size());
  f.close();
}

QByteArray readFile(const QString& path) {
  QFile f(path);
  assert(f.open(QIODevice::ReadOnly));
  return f.readAll();
}

} // namespace

int main(int argc, char** argv) {
  QCoreApplication app(argc, argv);

  QTemporaryDir tmp;
  assert(tmp.isValid());
  const QString root = tmp.path();

  // 1. FIFO non-blocking guard in readTextPreviewSync (must return immediately, never hang!)
  const QString fifoPath = root + QStringLiteral("/pipe.txt");
  assert(::mkfifo(QFile::encodeName(fifoPath).constData(), 0600) == 0);
  QElapsedTimer fifoTimer;
  fifoTimer.start();
  const QString fifoPrev = readTextPreviewSync(fifoPath, 4096);
  assert(fifoPrev.isEmpty());
  assert(fifoTimer.elapsed() < 500);

  // Regular file preview still works
  const QString regPath = root + QStringLiteral("/hello.txt");
  writeFile(regPath, "Hello Lerp Files!");
  assert(readTextPreviewSync(regPath, 4096) == QStringLiteral("Hello Lerp Files!"));

  // 2. End-to-end FileEngine on Qt6 QEventDispatcherGlib:
  //    Create folder, Copy with atomic Replace conflict, Undo/Redo, Compress & Extract!
  int reloads = 0;
  int conflicts = 0;
  FileEngineCallbacks cb;
  cb.onReloadNeeded = [&](QString) { ++reloads; };
  cb.onConflict = [&](luciole::TransferConflict c, bool allowReplace,
                      std::function<void(luciole::TransferConflictChoice, bool)> resolve) {
    ++conflicts;
    assert(allowReplace);
    // Verify symlink-vs-dir / file-vs-file accuracy and choose Replace
    resolve(c.canMerge ? luciole::TransferConflictChoice::Merge : luciole::TransferConflictChoice::Replace, false);
  };

  FileEngine engine(std::move(cb));

  // Create folder + file via engine
  engine.createFolder(root, QStringLiteral("dest"));
  pumpUntil([&] { return !engine.busy() && QDir(root + QStringLiteral("/dest")).exists(); });

  const QString destDir = root + QStringLiteral("/dest");
  const QString srcFile = root + QStringLiteral("/doc.txt");
  const QString dstFile = destDir + QStringLiteral("/doc.txt");
  writeFile(srcFile, "new-version-v2");
  writeFile(dstFile, "old-version-v1");

  // Copy over existing file -> triggers conflict dialog -> atomic RENAME_EXCHANGE replace!
  engine.startTransfer({srcFile}, destDir, false);
  pumpUntil([&] { return !engine.busy() && conflicts == 1; });
  assert(readFile(dstFile) == "new-version-v2");
  assert(readFile(srcFile) == "new-version-v2");

  // Rename + Proof-based Undo + Redo!
  engine.renameSingle(dstFile, QStringLiteral("renamed.txt"));
  const QString renamedFile = destDir + QStringLiteral("/renamed.txt");
  pumpUntil([&] { return !engine.busy() && QFile::exists(renamedFile); });
  assert(!QFile::exists(dstFile));

  engine.undo();
  pumpUntil([&] { return !engine.busy() && QFile::exists(dstFile); });
  assert(!QFile::exists(renamedFile));

  engine.redo();
  pumpUntil([&] { return !engine.busy() && QFile::exists(renamedFile); });
  assert(!QFile::exists(dstFile));

  // Compress + Extract via libarchive ArchiveService (zero shell calls!)
  const QString zipPath = root + QStringLiteral("/bundle.zip");
  const auto fmt = FileEngine::archiveFormatForName(QStringLiteral("bundle.zip"));
  assert(fmt.has_value());
  engine.compressItems({renamedFile}, zipPath, *fmt);
  pumpUntil([&] { return !engine.busy() && QFile::exists(zipPath); });

  const QString extractParent = root + QStringLiteral("/out");
  assert(QDir().mkpath(extractParent));
  engine.extractArchive(zipPath, extractParent);
  pumpUntil([&] { return !engine.busy() && QFile::exists(extractParent + QStringLiteral("/bundle/renamed.txt")); });
  assert(readFile(extractParent + QStringLiteral("/bundle/renamed.txt")) == "new-version-v2");

  // PermissionService: setExecutableBit on 0600 file must ONLY set owner +x (0700), never world +x (0711)!
  assert(::chmod(QFile::encodeName(srcFile).constData(), 0600) == 0);
  bool permDone = false;
  bool permOk = false;
  engine.setExecutableBit(srcFile, true, [&](bool ok, QString) {
    permOk = ok;
    permDone = true;
  });
  pumpUntil([&] { return permDone; });
  assert(permOk);
  struct stat st{};
  assert(::stat(QFile::encodeName(srcFile).constData(), &st) == 0);
  assert((st.st_mode & 0777) == 0700);

  // DirectorySession + FileEngine::toFileEntries on Qt6 GMainContext
  luciole::DirectorySession session;
  bool sessionReady = false;
  session.setChangedCallback([&]() {
    if (session.snapshot().status == luciole::DirectoryStatus::Ready) sessionReady = true;
  });
  session.open(FileEngine::locationFromLocalPath(root));
  pumpUntil([&] { return sessionReady; });
  const QVector<FileEntry> listed = FileEngine::toFileEntries(session.snapshot().entries, false);
  assert(listed.size() >= 3);
  session.setChangedCallback({});
  session.cancel();

  // Multi-job activity tracking & cleanup
  const auto activities = engine.jobActivities();
  assert(!activities.empty());
  assert(engine.activeJobCount() == 0);
  engine.clearFinishedJobs();
  assert(engine.jobActivities().empty());

  engine.shutdown();
  std::printf("files_facade_test: ALL PASSED (reloads=%d, conflicts=%d, listed=%lld)\n",
              reloads, conflicts, static_cast<long long>(listed.size()));
  return 0;
}
