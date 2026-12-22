find_package(Python3 REQUIRED COMPONENTS Interpreter)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(ENGINE_GIO REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)
pkg_check_modules(ENGINE_ARCHIVE REQUIRED IMPORTED_TARGET libarchive)
pkg_check_modules(ENGINE_LZMA REQUIRED IMPORTED_TARGET liblzma)
pkg_check_modules(ENGINE_CURL REQUIRED IMPORTED_TARGET libcurl)
pkg_check_modules(ENGINE_XML REQUIRED IMPORTED_TARGET libxml-2.0)
pkg_check_modules(ENGINE_ACL REQUIRED IMPORTED_TARGET libacl)

set(LUCIOLE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(LUCIOLE_SRC "${LUCIOLE_ROOT}/src")
set(GENERATED_I18N_INC "${CMAKE_CURRENT_BINARY_DIR}/generated/i18n_catalog_en.inc")

add_custom_command(
  OUTPUT "${GENERATED_I18N_INC}"
  COMMAND "${Python3_EXECUTABLE}"
    "${CMAKE_CURRENT_SOURCE_DIR}/i18n/gen_catalog.py"
    "${LUCIOLE_ROOT}/assets/translations/en.json"
    "${GENERATED_I18N_INC}"
  DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/i18n/gen_catalog.py"
    "${LUCIOLE_ROOT}/assets/translations/en.json"
  COMMENT "Generating embedded English catalog for lerp-files-engine"
)

add_library(lerp-files-engine STATIC
  "${GENERATED_I18N_INC}"
  i18n/i18n.cpp
  i18n/i18n_service.cpp

  # fs module
  "${LUCIOLE_SRC}/fs/archive_type.cpp"
  "${LUCIOLE_SRC}/fs/atomic_file.cpp"
  "${LUCIOLE_SRC}/fs/background_job.cpp"
  "${LUCIOLE_SRC}/fs/cancel_token.cpp"
  "${LUCIOLE_SRC}/fs/custom_icons.cpp"
  "${LUCIOLE_SRC}/fs/directory_entries.cpp"
  "${LUCIOLE_SRC}/fs/directory_session.cpp"
  "${LUCIOLE_SRC}/fs/directory_watch.cpp"
  "${LUCIOLE_SRC}/fs/drive_monitor.cpp"
  "${LUCIOLE_SRC}/fs/disk_usage.cpp"
  "${LUCIOLE_SRC}/fs/disk_usage_walk.cpp"
  "${LUCIOLE_SRC}/fs/entry_access.cpp"
  "${LUCIOLE_SRC}/fs/file_error.cpp"
  "${LUCIOLE_SRC}/fs/file_icon_source.cpp"
  "${LUCIOLE_SRC}/fs/file_filter.cpp"
  "${LUCIOLE_SRC}/fs/file_metadata.cpp"
  "${LUCIOLE_SRC}/fs/file_query.cpp"
  "${LUCIOLE_SRC}/fs/filename.cpp"
  "${LUCIOLE_SRC}/fs/folder_icon.cpp"
  "${LUCIOLE_SRC}/fs/folder_totals.cpp"
  "${LUCIOLE_SRC}/fs/folder_item_count.cpp"
  "${LUCIOLE_SRC}/fs/folder_totals_walk.cpp"
  "${LUCIOLE_SRC}/fs/gio_interop.cpp"
  "${LUCIOLE_SRC}/fs/heap_trim.cpp"
  "${LUCIOLE_SRC}/fs/interned_text.cpp"
  "${LUCIOLE_SRC}/fs/link_target.cpp"
  "${LUCIOLE_SRC}/fs/location.cpp"
  "${LUCIOLE_SRC}/fs/location_mount.cpp"
  "${LUCIOLE_SRC}/fs/mount_interaction.cpp"
  "${LUCIOLE_SRC}/fs/native_listing.cpp"
  "${LUCIOLE_SRC}/fs/removable_block_device.cpp"
  "${LUCIOLE_SRC}/fs/removable_mounts.cpp"
  "${LUCIOLE_SRC}/fs/system_mounts.cpp"
  "${LUCIOLE_SRC}/fs/systemd_mounts.cpp"
  "${LUCIOLE_SRC}/fs/system_mount_monitor.cpp"
  "${LUCIOLE_SRC}/fs/network_listing.cpp"
  "${LUCIOLE_SRC}/fs/ws_discovery.cpp"
  "${LUCIOLE_SRC}/fs/ws_discovery_metadata.cpp"
  "${LUCIOLE_SRC}/fs/ws_discovery_protocol.cpp"
  "${LUCIOLE_SRC}/fs/transfer_location.cpp"
  "${LUCIOLE_SRC}/fs/parallel_tree_walk.cpp"
  "${LUCIOLE_SRC}/fs/posix_fd.cpp"
  "${LUCIOLE_SRC}/fs/storage_kind.cpp"
  "${LUCIOLE_SRC}/fs/recursive_search.cpp"
  "${LUCIOLE_SRC}/fs/recent_files.cpp"
  "${LUCIOLE_SRC}/fs/trash_info.cpp"
  "${LUCIOLE_SRC}/fs/trash_availability.cpp"
  "${LUCIOLE_SRC}/fs/xdg_dirs.cpp"

  # operations module
  "${LUCIOLE_SRC}/operations/archive_icons.cpp"
  "${LUCIOLE_SRC}/operations/archive_input.cpp"
  "${LUCIOLE_SRC}/operations/archive_provider_process.cpp"
  "${LUCIOLE_SRC}/operations/archive_rar_input.cpp"
  "${LUCIOLE_SRC}/operations/archive_sevenzip.cpp"
  "${LUCIOLE_SRC}/operations/archive_xz_input.cpp"
  "${LUCIOLE_SRC}/operations/archive_service.cpp"
  "${LUCIOLE_SRC}/operations/archive_batch.cpp"
  "${LUCIOLE_SRC}/operations/archive_reader.cpp"
  "${LUCIOLE_SRC}/operations/archive_support.cpp"
  "${LUCIOLE_SRC}/operations/archive_writer.cpp"
  "${LUCIOLE_SRC}/operations/batch_rename_service.cpp"
  "${LUCIOLE_SRC}/operations/create_service.cpp"
  "${LUCIOLE_SRC}/operations/create_receipt.cpp"
  "${LUCIOLE_SRC}/operations/move_receipt.cpp"
  "${LUCIOLE_SRC}/operations/move_sequence.cpp"
  "${LUCIOLE_SRC}/operations/copy_receipt.cpp"
  "${LUCIOLE_SRC}/operations/copied_move_receipt.cpp"
  "${LUCIOLE_SRC}/operations/copy_history_tree.cpp"
  "${LUCIOLE_SRC}/operations/creation_stage.cpp"
  "${LUCIOLE_SRC}/operations/history_mount.cpp"
  "${LUCIOLE_SRC}/operations/empty_trash_service.cpp"
  "${LUCIOLE_SRC}/operations/permission_accounts.cpp"
  "${LUCIOLE_SRC}/operations/permission_jobs.cpp"
  "${LUCIOLE_SRC}/operations/permission_service.cpp"
  "${LUCIOLE_SRC}/operations/permission_target.cpp"
  "${LUCIOLE_SRC}/operations/permission_walk.cpp"
  "${LUCIOLE_SRC}/operations/posix_acl.cpp"
  "${LUCIOLE_SRC}/operations/rename_service.cpp"
  "${LUCIOLE_SRC}/operations/rename_receipt.cpp"
  "${LUCIOLE_SRC}/operations/restore_service.cpp"
  "${LUCIOLE_SRC}/operations/template_catalog.cpp"
  "${LUCIOLE_SRC}/operations/transfer_copy.cpp"
  "${LUCIOLE_SRC}/operations/transfer_estimate.cpp"
  "${LUCIOLE_SRC}/operations/transfer_pacing.cpp"
  "${LUCIOLE_SRC}/operations/transfer_service.cpp"
  "${LUCIOLE_SRC}/operations/operation_history.cpp"
  "${LUCIOLE_SRC}/operations/provider_transfer.cpp"
  "${LUCIOLE_SRC}/operations/provider_item.cpp"
  "${LUCIOLE_SRC}/operations/provider_copy_proof.cpp"
  "${LUCIOLE_SRC}/operations/provider_copy_receipt.cpp"
  "${LUCIOLE_SRC}/operations/transfer_staging.cpp"
  "${LUCIOLE_SRC}/operations/transfer_writeback.cpp"
  "${LUCIOLE_SRC}/operations/trash_item.cpp"
  "${LUCIOLE_SRC}/operations/trash_receipt.cpp"
  "${LUCIOLE_SRC}/operations/trash_service.cpp"
)

target_compile_features(lerp-files-engine PUBLIC cxx_std_23)
set_target_properties(lerp-files-engine PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(lerp-files-engine
  PUBLIC
    "${LUCIOLE_SRC}"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_BINARY_DIR}/generated"
)
target_link_libraries(lerp-files-engine
  PUBLIC
    PkgConfig::ENGINE_GIO
    PkgConfig::ENGINE_ARCHIVE
    PkgConfig::ENGINE_LZMA
    PkgConfig::ENGINE_CURL
    PkgConfig::ENGINE_XML
    PkgConfig::ENGINE_ACL
    Threads::Threads
)
target_compile_options(lerp-files-engine PRIVATE -O2)
