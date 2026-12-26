#include "FilesPermissionsSheet.hpp"

#include "lerp/kit/UI.hpp"
#include "operations/permission_accounts.h"
#include "operations/permission_service.h"
#include "operations/posix_acl.h"

#include <QPointer>
#include <QStringList>

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

using namespace lerp::kit;
namespace T = lerp::kit::Tokens;

namespace lerp::files {

namespace {

int rwBitsToComboIdx(std::uint32_t rwBits, bool hasMixed) {
  int base = 0;
  switch (rwBits & 6U) {
    case 0U: base = 0; break; // None
    case 4U: base = 1; break; // Read only
    case 2U: base = 2; break; // Write only
    case 6U: base = 3; break; // Read & Write
    default: base = 0; break;
  }
  return hasMixed ? (base + 1) : base;
}

std::optional<std::uint32_t> comboIdxToRwBits(int idx, bool hasMixed) {
  if (hasMixed) {
    if (idx <= 0) return std::nullopt;
    idx -= 1;
  }
  switch (idx) {
    case 0: return 0U; // None
    case 1: return 4U; // Read only
    case 2: return 2U; // Write only
    case 3: return 6U; // Read & Write
    default: return std::nullopt;
  }
}

std::vector<QString> rwOptions(bool hasMixed) {
  std::vector<QString> opts;
  if (hasMixed) opts.push_back(QStringLiteral("Mixed"));
  opts.push_back(QStringLiteral("None"));
  opts.push_back(QStringLiteral("Read only"));
  opts.push_back(QStringLiteral("Write only"));
  opts.push_back(QStringLiteral("Read & Write"));
  return opts;
}

QString formatRwxTriplet(std::uint32_t bits) {
  QString s;
  s.reserve(3);
  s += (bits & 4U) ? QLatin1Char('r') : QLatin1Char('-');
  s += (bits & 2U) ? QLatin1Char('w') : QLatin1Char('-');
  s += (bits & 1U) ? QLatin1Char('x') : QLatin1Char('-');
  return s;
}

QString formatModeSummary(std::uint32_t mode) {
  const QString rwx = formatRwxTriplet((mode >> 6) & 7U) +
                      formatRwxTriplet((mode >> 3) & 7U) +
                      formatRwxTriplet(mode & 7U);
  return QStringLiteral("Mode 0%1 (%2)")
      .arg(QString::number(mode & 07777U, 8).rightJustified(3, QLatin1Char('0')), rwx);
}

QString formatAclPermHuman(std::uint32_t perms) {
  QStringList parts;
  if (perms & 4U) parts << QStringLiteral("Read");
  if (perms & 2U) parts << QStringLiteral("Write");
  if (perms & 1U) parts << QStringLiteral("Execute");
  const QString desc = parts.isEmpty() ? QStringLiteral("No access") : parts.join(QStringLiteral(", "));
  return QStringLiteral("%1 (%2)").arg(desc, formatRwxTriplet(perms));
}

QString resolveAclQualifierDisplay(luciole::AclTag tag, const std::string& qualifier) {
  if (qualifier.empty()) return QStringLiteral("Unknown");
  std::uint32_t id = 0;
  const auto parsed = std::from_chars(qualifier.data(), qualifier.data() + qualifier.size(), id);
  if (parsed.ec == std::errc{} && parsed.ptr == qualifier.data() + qualifier.size()) {
    try {
      const std::string name = luciole::accountName(
          id, tag == luciole::AclTag::User ? luciole::AccountKind::User : luciole::AccountKind::Group);
      if (!name.empty()) {
        return QString::fromStdString(name);
      }
    } catch (const std::exception&) {
    }
  }
  return QString::fromStdString(qualifier);
}

std::uint32_t recomputeAclMask(const std::vector<luciole::AclEntry>& entries) {
  std::uint32_t mask = 0;
  for (const auto& e : entries) {
    if (e.tag == luciole::AclTag::OwningGroup ||
        e.tag == luciole::AclTag::User ||
        e.tag == luciole::AclTag::Group) {
      mask |= (e.permissions & 7U);
    }
  }
  return mask;
}

struct PermissionsSheetSession : std::enable_shared_from_this<PermissionsSheetSession> {
  QPointer<Window> win;
  std::function<void()> onApplied;
  std::shared_ptr<luciole::PermissionService> service;
  std::shared_ptr<bool> alive = std::make_shared<bool>(true);

  QString targetHeading;
  bool anyDirectory = false;
  bool isMultiple = false;

  // Editable form state synced from PermissionSnapshot::info
  bool formInitialized = false;
  std::uint32_t baseMode = 0;
  bool ownerMixed = false;
  bool groupMixed = false;
  bool otherMixed = false;
  bool execMixed = false;
  bool ownerDirty = false;
  bool groupDirty = false;
  bool otherDirty = false;
  bool execDirty = false;
  int ownerComboIdx = 0;
  int groupComboIdx = 0;
  int otherComboIdx = 0;
  bool execChecked = false;
  bool recursiveChecked = false;
  QString initialOwnerText;
  QString initialGroupText;
  QString editedOwnerText;
  QString editedGroupText;

  // Save tracking
  bool pendingBasicApply = false;
  bool pendingAclApply = false;

  // Live UI widget pointers
  QPointer<FlexItem> root;
  QPointer<ScrollView> scrollView;
  QPointer<FlexItem> loadingWrap;
  QPointer<Spinner> spinner;
  QPointer<Label> loadingLbl;
  QPointer<ProgressBar> progressBar;
  QPointer<InlineMessage> bannerMsg;
  QPointer<FlexItem> formStack;
  QPointer<PreferencesGroup> basicGroup;
  QPointer<Label> footerStatusLbl;
  QPointer<Button> cancelBtn;
  QPointer<Button> applyBtn;

  void shutdownAndCancel() {
    *alive = false;
    if (service) {
      service->setChangedCallback({});
      service->cancel();
    }
  }

  void showInlineError(const QString& title, const QString& text, MessageTone tone = MessageTone::Danger) {
    if (!bannerMsg) return;
    bannerMsg->setTone(tone);
    bannerMsg->setTitle(title);
    bannerMsg->setText(text);
    bannerMsg->setRevealed(true);
    bannerMsg->setVisibleInLayout(true);
    if (root) root->markLayoutDirty();
  }

  void hideInlineBanner() {
    if (!bannerMsg) return;
    bannerMsg->setVisibleInLayout(false);
  }

  std::uint32_t computePreviewMode() const {
    std::uint32_t mode = baseMode;
    if (auto bits = comboIdxToRwBits(ownerComboIdx, ownerMixed)) {
      mode = (mode & ~0600U) | ((*bits & 6U) << 6);
    }
    if (auto bits = comboIdxToRwBits(groupComboIdx, groupMixed)) {
      mode = (mode & ~0060U) | ((*bits & 6U) << 3);
    }
    if (auto bits = comboIdxToRwBits(otherComboIdx, otherMixed)) {
      mode = (mode & ~0006U) | (*bits & 6U);
    }
    if (execDirty || !execMixed) {
      if (execChecked) {
        std::uint32_t xBits = 0100U;
        if (mode & 0060U) xBits |= 0010U;
        if (mode & 0006U) xBits |= 0001U;
        mode = (mode & ~0111U) | xBits;
      } else {
        mode &= ~0111U;
      }
    }
    return mode;
  }

  void syncBasicGroupDescription() {
    if (!basicGroup) return;
    const auto& snap = service->snapshot();
    if (snap.multiple && snap.mixedMode != 0 && !ownerDirty && !groupDirty && !otherDirty && !execDirty) {
      basicGroup->setDescription(QStringLiteral("Mixed permissions across selected items"));
    } else {
      basicGroup->setDescription(formatModeSummary(computePreviewMode()));
    }
  }

  void applyAclRemoval(luciole::AclTag tag, const std::string& qualifier) {
    if (!service || service->busy()) return;
    const auto& snap = service->snapshot();
    if (!snap.info || !snap.info->acl || !snap.info->acl->editable) return;

    std::vector<luciole::AclEntry> entries = snap.info->acl->access;
    std::erase_if(entries, [&](const luciole::AclEntry& e) {
      return e.tag == tag && e.qualifier == qualifier;
    });

    const bool hasNamed = std::any_of(entries.begin(), entries.end(), [](const luciole::AclEntry& e) {
      return e.tag == luciole::AclTag::User || e.tag == luciole::AclTag::Group;
    });
    if (!hasNamed) {
      std::erase_if(entries, [](const luciole::AclEntry& e) { return e.tag == luciole::AclTag::Mask; });
    } else {
      const std::uint32_t maskPerms = recomputeAclMask(entries);
      auto maskIt = std::find_if(entries.begin(), entries.end(),
                                 [](const luciole::AclEntry& e) { return e.tag == luciole::AclTag::Mask; });
      if (maskIt != entries.end()) {
        maskIt->permissions = maskPerms;
      } else {
        entries.push_back({luciole::AclTag::Mask, {}, maskPerms});
      }
    }

    hideInlineBanner();
    pendingAclApply = true;
    pendingBasicApply = false;
    luciole::AclEdit edit;
    edit.access = std::move(entries);
    if (!service->applyAcl(std::move(edit))) {
      pendingAclApply = false;
      showInlineError(QStringLiteral("ACL Update Failed"), QStringLiteral("Could not apply ACL changes."));
    }
  }

  void applyAclAddition(luciole::AclTag tag, const QString& rawAccount, std::uint32_t perms) {
    if (!service || service->busy()) return;
    const auto& snap = service->snapshot();
    if (!snap.info || !snap.info->acl || !snap.info->acl->editable) return;

    const QString trimmed = rawAccount.trimmed();
    if (trimmed.isEmpty()) {
      showInlineError(QStringLiteral("Account Required"),
                      tag == luciole::AclTag::User
                          ? QStringLiteral("Enter a username or numeric UID.")
                          : QStringLiteral("Enter a group name or numeric GID."),
                      MessageTone::Warning);
      return;
    }

    std::string resolvedId;
    try {
      const std::uint32_t uidOrGid = luciole::accountId(
          trimmed.toStdString(),
          tag == luciole::AclTag::User ? luciole::AccountKind::User : luciole::AccountKind::Group);
      resolvedId = std::to_string(uidOrGid);
    } catch (const luciole::FileErrorException& ex) {
      showInlineError(QStringLiteral("Unknown Account"), QString::fromStdString(ex.error().message),
                      MessageTone::Warning);
      return;
    } catch (const std::exception& ex) {
      showInlineError(QStringLiteral("Invalid Account"), QString::fromUtf8(ex.what()), MessageTone::Warning);
      return;
    }

    std::vector<luciole::AclEntry> entries = snap.info->acl->access;
    auto existing = std::find_if(entries.begin(), entries.end(), [&](const luciole::AclEntry& e) {
      return e.tag == tag && e.qualifier == resolvedId;
    });
    if (existing != entries.end()) {
      existing->permissions = perms & 7U;
    } else {
      entries.push_back({tag, resolvedId, perms & 7U});
    }

    const std::uint32_t maskPerms = recomputeAclMask(entries);
    auto maskIt = std::find_if(entries.begin(), entries.end(),
                               [](const luciole::AclEntry& e) { return e.tag == luciole::AclTag::Mask; });
    if (maskIt != entries.end()) {
      maskIt->permissions |= maskPerms;
    } else {
      entries.push_back({luciole::AclTag::Mask, {}, maskPerms});
    }

    hideInlineBanner();
    pendingAclApply = true;
    pendingBasicApply = false;
    luciole::AclEdit edit;
    edit.access = std::move(entries);
    if (!service->applyAcl(std::move(edit))) {
      pendingAclApply = false;
      showInlineError(QStringLiteral("ACL Update Failed"), QStringLiteral("Could not apply ACL entry."));
    }
  }

  void triggerApplyBasic() {
    if (!service || service->busy()) return;
    const auto& snap = service->snapshot();
    if (!snap.info) return;
    const auto& info = *snap.info;

    luciole::PermissionEdit edit;
    edit.mask = 0U;
    std::uint32_t targetMode = baseMode;

    if (info.canMode) {
      if (auto bits = comboIdxToRwBits(ownerComboIdx, ownerMixed)) {
        if (!ownerMixed || ownerDirty) {
          edit.mask |= 0600U;
          targetMode = (targetMode & ~0600U) | ((*bits & 6U) << 6);
        }
      }
      if (auto bits = comboIdxToRwBits(groupComboIdx, groupMixed)) {
        if (!groupMixed || groupDirty) {
          edit.mask |= 0060U;
          targetMode = (targetMode & ~0060U) | ((*bits & 6U) << 3);
        }
      }
      if (auto bits = comboIdxToRwBits(otherComboIdx, otherMixed)) {
        if (!otherMixed || otherDirty) {
          edit.mask |= 0006U;
          targetMode = (targetMode & ~0006U) | (*bits & 6U);
        }
      }
      if (!execMixed || execDirty) {
        edit.mask |= 0111U;
        if (execChecked) {
          std::uint32_t xBits = 0100U;
          if (targetMode & 0060U) xBits |= 0010U;
          if (targetMode & 0006U) xBits |= 0001U;
          targetMode = (targetMode & ~0111U) | xBits;
        } else {
          targetMode &= ~0111U;
        }
      }
      if (edit.mask != 0U) {
        edit.mode = targetMode;
      }
    }

    if (info.canOwner) {
      const QString nextOwner = editedOwnerText.trimmed();
      if (!nextOwner.isEmpty() && nextOwner != initialOwnerText) {
        edit.owner = nextOwner.toStdString();
      }
    }
    if (info.canGroup) {
      const QString nextGroup = editedGroupText.trimmed();
      if (!nextGroup.isEmpty() && nextGroup != initialGroupText) {
        edit.group = nextGroup.toStdString();
      }
    }

    if (!edit.mode && !edit.owner && !edit.group) {
      if (win) win->hideOverlay();
      return;
    }

    hideInlineBanner();
    pendingBasicApply = true;
    pendingAclApply = false;

    bool started = false;
    if (recursiveChecked && (anyDirectory || info.directory)) {
      luciole::RecursivePermissionEdit rec;
      rec.files = edit;
      // Avoid forcing execute bit on ordinary files unless the user explicitly changed it.
      if (!execDirty && rec.files.mode) {
        rec.files.mask &= ~0111U;
      }
      if (edit.mode) {
        std::uint32_t dirMode = *edit.mode;
        std::uint32_t dirMask = edit.mask | 0111U;
        if (execChecked || !execDirty) {
          std::uint32_t dirX = 0U;
          if (dirMode & 0600U) dirX |= 0100U;
          if (dirMode & 0060U) dirX |= 0010U;
          if (dirMode & 0006U) dirX |= 0001U;
          dirMode = (dirMode & ~0111U) | dirX;
        } else {
          dirMode &= ~0111U;
        }
        rec.directoryMode = dirMode;
        rec.directoryMask = dirMask;
      }
      started = service->applyRecursive(std::move(rec));
    } else {
      started = service->apply(std::move(edit));
    }

    if (!started) {
      pendingBasicApply = false;
      showInlineError(QStringLiteral("Apply Failed"), QStringLiteral("Permissions could not be updated."));
    }
  }

  void rebuildForm() {
    if (!formStack || !service) return;
    formStack->clearChildren();
    basicGroup = nullptr;

    const auto& snap = service->snapshot();
    if (!snap.info) return;
    const auto& info = *snap.info;

    if (!formInitialized) {
      baseMode = info.mode;
      ownerMixed = snap.multiple && ((snap.mixedMode & 0600U) != 0U);
      groupMixed = snap.multiple && ((snap.mixedMode & 0060U) != 0U);
      otherMixed = snap.multiple && ((snap.mixedMode & 0006U) != 0U);
      execMixed = snap.multiple && ((snap.mixedMode & 0111U) != 0U);
      ownerDirty = false;
      groupDirty = false;
      otherDirty = false;
      execDirty = false;
      ownerComboIdx = ownerMixed ? 0 : rwBitsToComboIdx((info.mode >> 6) & 6U, false);
      groupComboIdx = groupMixed ? 0 : rwBitsToComboIdx((info.mode >> 3) & 6U, false);
      otherComboIdx = otherMixed ? 0 : rwBitsToComboIdx(info.mode & 6U, false);
      execChecked = (info.mode & 0100U) != 0U;
      initialOwnerText = snap.mixedOwner
          ? QString{}
          : (info.ownerName.empty() ? QString::number(info.owner) : QString::fromStdString(info.ownerName));
      initialGroupText = snap.mixedGroup
          ? QString{}
          : (info.groupName.empty() ? QString::number(info.group) : QString::fromStdString(info.groupName));
      editedOwnerText = initialOwnerText;
      editedGroupText = initialGroupText;
      formInitialized = true;
    }

    std::weak_ptr<PermissionsSheetSession> weakSelf = shared_from_this();

    // Target summary notice if editing is restricted or partial
    if (!info.reason.empty()) {
      formStack->addChild(
          ui::InlineMessage(QString::fromStdString(info.reason))
              .tone(MessageTone::Warning)
              .title(QStringLiteral("Limited Editing")),
          0.0);
    }

    // 1. Basic Permissions PreferencesGroup
    const bool showDirLabel = (anyDirectory || info.directory);
    PreferencesGroup* permGrp = ui::PreferencesGroup(QStringLiteral("Basic Permissions"))
        .ref(basicGroup)
        .rows(
            ui::ComboRow(QStringLiteral("Owner"))
                .subtitle(snap.mixedOwner
                              ? QStringLiteral("Multiple owners")
                              : (info.ownerName.empty() ? QString::number(info.owner)
                                                        : QString::fromStdString(info.ownerName)))
                .icon(IconId::User)
                .options(rwOptions(ownerMixed))
                .selectedIndex(ownerComboIdx)
                .comboWidth(148.0)
                .enabled(info.canMode)
                .onChanged([weakSelf](int idx) {
                  if (auto s = weakSelf.lock(); s && *s->alive) {
                    s->ownerComboIdx = idx;
                    s->ownerDirty = !s->ownerMixed || idx > 0;
                    s->syncBasicGroupDescription();
                  }
                }),
            ui::ComboRow(QStringLiteral("Group"))
                .subtitle(snap.mixedGroup
                              ? QStringLiteral("Multiple groups")
                              : (info.groupName.empty() ? QString::number(info.group)
                                                        : QString::fromStdString(info.groupName)))
                .icon(IconId::Users)
                .options(rwOptions(groupMixed))
                .selectedIndex(groupComboIdx)
                .comboWidth(148.0)
                .enabled(info.canMode)
                .onChanged([weakSelf](int idx) {
                  if (auto s = weakSelf.lock(); s && *s->alive) {
                    s->groupComboIdx = idx;
                    s->groupDirty = !s->groupMixed || idx > 0;
                    s->syncBasicGroupDescription();
                  }
                }),
            ui::ComboRow(QStringLiteral("Others"))
                .subtitle(QStringLiteral("All other users on this system"))
                .icon(IconId::Globe)
                .options(rwOptions(otherMixed))
                .selectedIndex(otherComboIdx)
                .comboWidth(148.0)
                .enabled(info.canMode)
                .onChanged([weakSelf](int idx) {
                  if (auto s = weakSelf.lock(); s && *s->alive) {
                    s->otherComboIdx = idx;
                    s->otherDirty = !s->otherMixed || idx > 0;
                    s->syncBasicGroupDescription();
                  }
                }),
            ui::SwitchRow(showDirLabel ? QStringLiteral("Enter folder") : QStringLiteral("Execute"))
                .subtitle(execMixed && !execDirty
                              ? QStringLiteral("Mixed across selected items")
                              : (showDirLabel ? QStringLiteral("Allow traversing into this folder")
                                              : QStringLiteral("Allow executing file as a program")))
                .icon(showDirLabel ? IconId::Folder : IconId::Terminal)
                .checked(execChecked)
                .enabled(info.canMode)
                .onToggled([weakSelf](bool checked) {
                  if (auto s = weakSelf.lock(); s && *s->alive) {
                    s->execChecked = checked;
                    s->execDirty = true;
                    s->syncBasicGroupDescription();
                  }
                }));
    syncBasicGroupDescription();
    formStack->addChild(permGrp, 0.0);

    // 2. Ownership PreferencesGroup
    PreferencesGroup* ownGrp = ui::PreferencesGroup(QStringLiteral("Ownership"));

    if (info.canOwner) {
      ownGrp->addRow(
          ui::EntryRow(QStringLiteral("Owner"))
              .placeholder(snap.mixedOwner ? QStringLiteral("Mixed — leave blank to keep")
                                           : QStringLiteral("Username or UID"))
              .text(editedOwnerText)
              .onTextChanged([weakSelf](const QString& text) {
                if (auto s = weakSelf.lock(); s && *s->alive) s->editedOwnerText = text;
              }));
    } else {
      ownGrp->addRow(
          ui::Row(QStringLiteral("Owner"))
              .icon(IconId::User)
              .subtitle(snap.mixedOwner
                            ? QStringLiteral("Mixed")
                            : (info.ownerName.empty()
                                   ? QString::number(info.owner)
                                   : QStringLiteral("%1 (%2)").arg(QString::fromStdString(info.ownerName))
                                         .arg(info.owner))));
    }

    if (info.canGroup) {
      ownGrp->addRow(
          ui::EntryRow(QStringLiteral("Group"))
              .placeholder(snap.mixedGroup ? QStringLiteral("Mixed — leave blank to keep")
                                           : QStringLiteral("Group name or GID"))
              .text(editedGroupText)
              .onTextChanged([weakSelf](const QString& text) {
                if (auto s = weakSelf.lock(); s && *s->alive) s->editedGroupText = text;
              }));
    } else {
      ownGrp->addRow(
          ui::Row(QStringLiteral("Group"))
              .icon(IconId::Users)
              .subtitle(snap.mixedGroup
                            ? QStringLiteral("Mixed")
                            : (info.groupName.empty()
                                   ? QString::number(info.group)
                                   : QStringLiteral("%1 (%2)").arg(QString::fromStdString(info.groupName))
                                         .arg(info.group))));
    }

    formStack->addChild(ownGrp, 0.0);

    // 3. Recursive Toggle (when any target is a directory)
    if (anyDirectory || info.directory) {
      formStack->addChild(
          ui::PreferencesGroup()
              .rows(
                  ui::SwitchRow(QStringLiteral("Apply to enclosed files & folders"))
                      .subtitle(QStringLiteral("Recursively update permissions and ownership inside subfolders"))
                      .icon(IconId::Layers)
                      .checked(recursiveChecked)
                      .enabled(info.canMode || info.canOwner || info.canGroup)
                      .onToggled([weakSelf](bool checked) {
                        if (auto s = weakSelf.lock(); s && *s->alive) s->recursiveChecked = checked;
                      })),
          0.0);
    }

    // 4. POSIX Access Control Lists (when supported)
    if (info.acl && info.acl->supported) {
      const auto& acl = *info.acl;
      PreferencesGroup* aclGrp = ui::PreferencesGroup(QStringLiteral("POSIX Access Control Lists"))
          .description((!acl.editable && !acl.message.empty())
                           ? QString::fromStdString(acl.message)
                           : QStringLiteral("Per-user and per-group rules beyond standard owner/group/others"));

      std::optional<std::uint32_t> maskBits;
      for (const auto& entry : acl.access) {
        if (entry.tag == luciole::AclTag::Mask) {
          maskBits = entry.permissions;
          break;
        }
      }

      int namedCount = 0;
      for (const auto& entry : acl.access) {
        if (entry.tag != luciole::AclTag::User && entry.tag != luciole::AclTag::Group) continue;
        ++namedCount;

        const bool isUser = (entry.tag == luciole::AclTag::User);
        const QString who = resolveAclQualifierDisplay(entry.tag, entry.qualifier);
        QString sub = formatAclPermHuman(entry.permissions);
        if (maskBits.has_value() && (entry.permissions & *maskBits) != entry.permissions) {
          sub += QStringLiteral("  ·  Effective: %1").arg(formatRwxTriplet(entry.permissions & *maskBits));
        }

        ActionRow* row = ui::Row(QStringLiteral("%1: %2").arg(isUser ? QStringLiteral("User") : QStringLiteral("Group"), who))
            .icon(isUser ? IconId::User : IconId::Users)
            .subtitle(sub);

        if (acl.editable) {
          const auto tagCopy = entry.tag;
          const std::string qualCopy = entry.qualifier;
          row->addSuffix(makeIconButton(
              IconId::Trash,
              [weakSelf, tagCopy, qualCopy]() {
                if (auto s = weakSelf.lock(); s && *s->alive) {
                  s->applyAclRemoval(tagCopy, qualCopy);
                }
              },
              T::ControlSize::Sm, 14.0, ButtonVariant::Ghost));
        }
        aclGrp->addRow(row);
      }

      if (namedCount == 0) {
        aclGrp->addRow(
            ui::Row(QStringLiteral("No Named ACL Rules"))
                .icon(IconId::Shield)
                .subtitle(QStringLiteral("Only base owner, group, and others entries are active.")));
      }

      // Add ACL Entry row (when editable)
      if (acl.editable) {
        auto selectedTag = std::make_shared<luciole::AclTag>(luciole::AclTag::User);

        TextField* accountField = ui::Input(QStringLiteral("Username or group…"))
            .controlHeight(T::ControlSize::Md);
        ComboBox* permCombo = ui::Combo({
                QStringLiteral("Read (r--)"),
                QStringLiteral("Read & Execute (r-x)"),
                QStringLiteral("Read & Write (rw-)"),
                QStringLiteral("Full Access (rwx)"),
                QStringLiteral("No Access (---)"),
            })
            .selectedIndex(2) // rw- default
            .controlHeight(T::ControlSize::Md);

        auto submitBound = [weakSelf, selectedTag,
                            accPtr = QPointer<TextField>(accountField),
                            permPtr = QPointer<ComboBox>(permCombo)]() {
          auto s = weakSelf.lock();
          auto* rawAccount = accPtr.data();
          auto* rawPerm = permPtr.data();
          if (!s || !*s->alive || !rawAccount || !rawPerm) return;
          static constexpr std::uint32_t kPermMap[5] = {4U, 5U, 6U, 7U, 0U};
          const int idx = std::clamp(rawPerm->selectedIndex(), 0, 4);
          s->applyAclAddition(*selectedTag, rawAccount->text(), kPermMap[idx]);
        };
        accountField->setOnAccepted(submitBound);

        aclGrp->addRow(
            ui::VStack()
                .padding(T::Space::Md, T::Space::Md)
                .spacing(T::Space::Sm)
                .children(
                    ui::Text(QStringLiteral("Add ACL Entry"))
                        .font(T::Type::BodySm, QFont::DemiBold)
                        .color(ColorRole::Text),
                    ui::HStack()
                        .align(FlexAlign::Center)
                        .spacing(T::Space::Sm)
                        .children(
                            ui::ToggleGroup()
                                .options({
                                    {QStringLiteral("user"), QStringLiteral("User"), IconId::User},
                                    {QStringLiteral("group"), QStringLiteral("Group"), IconId::Users},
                                })
                                .selectedIndex(0, true)
                                .onChanged([selectedTag](const std::vector<int>& idxs) {
                                  if (!idxs.empty()) {
                                    *selectedTag = (idxs.front() == 0) ? luciole::AclTag::User : luciole::AclTag::Group;
                                  }
                                }),
                            ui::Child(accountField, 1.0)),
                    ui::HStack()
                        .align(FlexAlign::Center)
                        .spacing(T::Space::Sm)
                        .children(
                            ui::Child(permCombo, 1.0),
                            ui::Btn(QStringLiteral("Add Rule"))
                                .icon(IconId::Plus)
                                .iconSize(14.0)
                                .variant(ButtonVariant::Secondary)
                                .font(T::Type::BodySm, QFont::Normal)
                                .controlHeight(T::ControlSize::Md)
                                .radius(T::Radius::Md)
                                .onClick(submitBound))));
      }

      // Raw summary expander using luciole::describeAcl for power-user inspection
      const QString aclSummaryText = QString::fromStdString(luciole::describeAcl(acl)).trimmed();
      if (!aclSummaryText.isEmpty()) {
        aclGrp->addRow(
            ui::ExpanderRow(QStringLiteral("ACL Details"))
                .subtitle(QStringLiteral("View effective access and default tables"))
                .icon(IconId::Info)
                .rows(
                    ui::VStack()
                        .padding(T::Space::Sm, T::Space::Md)
                        .children(
                            ui::Text(aclSummaryText)
                                .fontSize(T::Type::Caption)
                                .color(ColorRole::TextMuted)
                                .wrap(true))));
      }

      formStack->addChild(aclGrp, 0.0);
    }

    if (scrollView) scrollView->syncContentGeometry();
  }

  void syncUi() {
    if (!*alive || !service) return;
    const auto& snap = service->snapshot();
    const bool loading = (snap.phase == luciole::PermissionPhase::Loading);
    const bool saving = (snap.phase == luciole::PermissionPhase::Saving);
    const bool ready = (snap.phase == luciole::PermissionPhase::Ready && snap.info.has_value());

    // Handle completion of a pending apply or ACL operation.
    if (ready && !saving) {
      if (pendingBasicApply) {
        pendingBasicApply = false;
        if (!snap.failed()) {
          if (onApplied) onApplied();
          if (win) {
            win->showToast(QStringLiteral("Permissions updated"), ToastTone::Success);
            win->hideOverlay();
          }
          return;
        }
        const QString errText = snap.error
            ? QString::fromStdString(snap.error->message)
            : (!snap.message.empty() ? QString::fromStdString(snap.message)
                                     : QStringLiteral("Some permission changes failed."));
        showInlineError(QStringLiteral("Could Not Apply Permissions"), errText, MessageTone::Danger);
      } else if (pendingAclApply) {
        pendingAclApply = false;
        if (!snap.failed()) {
          if (onApplied) onApplied();
          if (win) win->showToast(QStringLiteral("ACL updated"), ToastTone::Success);
          formInitialized = false;
          rebuildForm();
        } else {
          const QString errText = snap.error
              ? QString::fromStdString(snap.error->message)
              : QStringLiteral("Could not update POSIX ACL.");
          showInlineError(QStringLiteral("ACL Update Failed"), errText, MessageTone::Danger);
        }
      }
    }

    if (loadingWrap) {
      const bool showBusy = loading || saving;
      loadingWrap->setVisibleInLayout(showBusy);
      if (spinner) spinner->setSpinning(showBusy);
      if (showBusy) {
        if (loadingLbl) {
          if (loading) {
            loadingLbl->setText(QStringLiteral("Inspecting permissions…"));
          } else if (service->collecting()) {
            loadingLbl->setText(QStringLiteral("Collecting enclosed items…"));
          } else {
            loadingLbl->setText(QStringLiteral("Applying changes…"));
          }
        }
        if (progressBar) {
          const std::size_t tot = service->total();
          if (tot > 0 && !service->collecting()) {
            progressBar->setIndeterminate(false);
            progressBar->setFraction(std::clamp(static_cast<double>(service->completed()) / static_cast<double>(tot),
                                                0.0, 1.0));
          } else {
            progressBar->setIndeterminate(true);
          }
        }
      }
    }

    if (snap.phase == luciole::PermissionPhase::Error ||
        (snap.phase == luciole::PermissionPhase::Ready && !snap.info)) {
      const QString msg = snap.error
          ? QString::fromStdString(snap.error->message)
          : (!snap.message.empty() ? QString::fromStdString(snap.message)
                                   : QStringLiteral("Permissions are not available for this item."));
      showInlineError(QStringLiteral("Permissions Unavailable"), msg, MessageTone::Warning);
    }

    if (formStack) {
      formStack->setVisibleInLayout(ready);
      if (ready && !formInitialized) {
        rebuildForm();
      }
    }

    const bool canEdit = ready && (snap.info->canMode || snap.info->canOwner || snap.info->canGroup);
    if (applyBtn) applyBtn->setEnabled(canEdit && !saving && !loading);
    if (cancelBtn) cancelBtn->setText(saving ? QStringLiteral("Stop") : QStringLiteral("Cancel"));
    if (footerStatusLbl) {
      if (saving) {
        footerStatusLbl->setText(QStringLiteral("Saving…"));
      } else if (loading) {
        footerStatusLbl->setText(QStringLiteral("Loading…"));
      } else {
        footerStatusLbl->setText(targetHeading);
      }
    }

    if (scrollView) scrollView->syncContentGeometry();
    if (root) root->markLayoutDirty();
  }
};

} // namespace

void showPermissionsAndAclSheet(Window* win,
                                std::vector<luciole::DirectoryEntry> entries,
                                std::function<void()> onApplied) {
  if (!win || entries.empty()) return;

  auto session = std::make_shared<PermissionsSheetSession>();
  session->win = win;
  session->onApplied = std::move(onApplied);
  session->service = std::make_shared<luciole::PermissionService>();
  session->isMultiple = (entries.size() > 1);
  for (const auto& e : entries) {
    if (e.type == luciole::FileType::Directory || e.linksToDirectory) {
      session->anyDirectory = true;
      break;
    }
  }
  if (entries.size() == 1) {
    const std::string& disp = entries[0].displayName();
    session->targetHeading = disp.empty() ? QString::fromStdString(entries[0].name) : QString::fromStdString(disp);
  } else {
    session->targetHeading = QStringLiteral("%1 items selected").arg(entries.size());
  }

  const qreal bodyH = std::min<qreal>(520.0, std::max<qreal>(340.0, win->height() - 150.0));
  std::weak_ptr<PermissionsSheetSession> weakSession = session;

  FlexItem* body = ui::VStack()
      .ref(session->root)
      .fixedHeight(bodyH)
      .spacing(T::Space::Md)
      .children(
          // Scrollable content region (so footer stays pinned at the bottom)
          ui::Scroll()
              .ref(session->scrollView)
              .contentPadding(T::Space::None, T::Space::Xs)
              .contentSpacing(T::Space::Md)
              .grow(1.0)
              .children(
                  ui::InlineMessage()
                      .ref(session->bannerMsg)
                      .tone(MessageTone::Danger)
                      .visible(false),
                  ui::VStack()
                      .ref(session->loadingWrap)
                      .align(FlexAlign::Center)
                      .justify(FlexJustify::Center)
                      .spacing(T::Space::Md)
                      .padding(T::Space::Xxl, T::Space::Xl)
                      .children(
                          ui::Spinner(24.0)
                              .ref(session->spinner)
                              .color(ColorRole::TextMuted),
                          ui::Text(QStringLiteral("Inspecting permissions…"))
                              .ref(session->loadingLbl)
                              .fontSize(T::Type::BodySm)
                              .color(ColorRole::TextSecondary),
                          ui::ProgressBar()
                              .ref(session->progressBar)
                              .barHeight(T::Space::Xs + T::Space::Xxs)
                              .indeterminate(true)
                              .width(240.0)),
                  ui::VStack()
                      .ref(session->formStack)
                      .spacing(T::Space::Md)
                      .visible(false)),
          // Fixed Footer Row
          ui::HStack()
              .align(FlexAlign::Center)
              .spacing(T::Space::Sm)
              .children(
                  ui::Text(session->targetHeading)
                      .ref(session->footerStatusLbl)
                      .fontSize(T::Type::Caption)
                      .color(ColorRole::TextMuted)
                      .elide(TextElide::Middle)
                      .grow(1.0),
                  ui::Btn(QStringLiteral("Cancel"))
                      .ref(session->cancelBtn)
                      .variant(ButtonVariant::Subtle)
                      .font(T::Type::BodySm, QFont::Normal)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md)
                      .onClick([weakSession]() {
                        auto s = weakSession.lock();
                        if (!s || !*s->alive) return;
                        if (s->service && s->service->busy() &&
                            s->service->snapshot().phase == luciole::PermissionPhase::Saving) {
                          s->service->cancel();
                          return;
                        }
                        if (s->win) s->win->hideOverlay();
                      }),
                  ui::Btn(QStringLiteral("Apply Changes"))
                      .ref(session->applyBtn)
                      .icon(IconId::ShieldLock)
                      .iconSize(14.0)
                      .variant(ButtonVariant::Primary)
                      .font(T::Type::BodySm, QFont::DemiBold)
                      .controlHeight(T::ControlSize::Md)
                      .radius(T::Radius::Md)
                      .enabled(false)
                      .onClick([weakSession]() {
                        if (auto s = weakSession.lock(); s && *s->alive) {
                          s->triggerApplyBasic();
                        }
                      })));

  auto alive = session->alive;
  session->service->setChangedCallback([weakSession, alive]() {
    if (!*alive) return;
    if (auto s = weakSession.lock()) {
      s->syncUi();
    }
  });

  showBottomSheet(win, {
      .title = QStringLiteral("Permissions & Access Control"),
      .content = body,
      .maxWidth = 548.0,
      .maxHeight = 560.0,
      .onDismiss = [session]() { session->shutdownAndCancel(); },
  });

  bool started = false;
  if (entries.size() == 1) {
    if (entries[0].identity().has_value()) {
      started = session->service->prepare(std::move(entries[0]));
    } else {
      started = session->service->prepare(entries[0].location());
    }
  } else {
    started = session->service->prepare(std::move(entries));
  }

  if (!started) {
    session->showInlineError(QStringLiteral("Permissions Unavailable"),
                             QStringLiteral("Could not inspect permissions for the selected items."),
                             MessageTone::Warning);
  }
  session->syncUi();
}

} // namespace lerp::files
