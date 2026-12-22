#include "i18n/i18n_service.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

namespace i18n {

namespace {

#include "i18n_catalog_en.inc"

} // namespace

Service& Service::instance() {
  static auto* s_instance = new Service;
  return *s_instance;
}

bool Service::loadCatalog(std::string_view /*lang*/, Catalog& /*out*/) const {
  return true;
}

void Service::init(std::string_view preferredLang) {
  m_requestedLanguage = std::string(preferredLang);
  m_language = "en";
  m_rtl = false;
}

void Service::setLanguage(std::string_view lang) {
  init(lang);
}

std::string_view Service::lookup(std::string_view dottedKey) const {
  if (auto it = m_active.find(dottedKey); it != m_active.end()) {
    return it->second;
  }
  auto it = std::lower_bound(
      kEnglishCatalog.begin(), kEnglishCatalog.end(), dottedKey,
      [](const auto& entry, std::string_view key) { return entry.first < key; });
  if (it != kEnglishCatalog.end() && it->first == dottedKey) {
    return it->second;
  }
  return {};
}

} // namespace i18n
