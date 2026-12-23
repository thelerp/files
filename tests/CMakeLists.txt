# Fault-injection shared library to test renameat2 EINVAL/ENOSYS fallback paths
add_library(rename_flags_unsupported MODULE rename_flags_unsupported.cpp)
target_link_libraries(rename_flags_unsupported PRIVATE ${CMAKE_DL_LIBS})

function(lerp_files_add_engine_test test_name source_file)
  set(target_name "tst_engine_${test_name}")
  add_executable(${target_name}
    "${source_file}"
    "test_gio_init.cpp"
    "${CMAKE_SOURCE_DIR}/src/event_loop/glib_poll_source.cpp"
  )
  target_compile_features(${target_name} PRIVATE cxx_std_23)
  target_include_directories(${target_name} PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_SOURCE_DIR}/src"
    "${CMAKE_SOURCE_DIR}/lib"
    "${CMAKE_SOURCE_DIR}/engine"
  )
  target_link_libraries(${target_name} PRIVATE lerp-files-engine)
  # Luciole's test_check.h requires NDEBUG not to be defined
  target_compile_options(${target_name} PRIVATE -UNDEBUG -O2)
  add_test(NAME "engine_${test_name}" COMMAND ${target_name})
  set_tests_properties("engine_${test_name}" PROPERTIES
    ENVIRONMENT "G_DEBUG=fatal-warnings;GIO_USE_VFS=local"
    TIMEOUT 120
  )
endfunction()

lerp_files_add_engine_test(posix_rename posix_rename_test.cpp)
lerp_files_add_engine_test(atomic_file atomic_file_test.cpp)
lerp_files_add_engine_test(transfer_service transfer_service_test.cpp)
lerp_files_add_engine_test(empty_trash_service empty_trash_service_test.cpp)
lerp_files_add_engine_test(restore_service restore_service_test.cpp)
lerp_files_add_engine_test(batch_rename_service batch_rename_service_test.cpp)
lerp_files_add_engine_test(permission_service permission_service_test.cpp)
lerp_files_add_engine_test(archive_service archive_service_test.cpp)
lerp_files_add_engine_test(provider_transfer provider_transfer_test.cpp)
lerp_files_add_engine_test(directory_session directory_session_test.cpp)
lerp_files_add_engine_test(disk_usage disk_usage_test.cpp)
lerp_files_add_engine_test(drive_unmount drive_unmount_test.cpp)
lerp_files_add_engine_test(storage_kind storage_kind_test.cpp)

# Fault-injection rename refusal & fallback tests (LD_PRELOAD)
add_executable(tst_engine_rename_refusal
  rename_refusal_test.cpp
  "${CMAKE_SOURCE_DIR}/src/event_loop/glib_poll_source.cpp"
)
target_compile_features(tst_engine_rename_refusal PRIVATE cxx_std_23)
target_include_directories(tst_engine_rename_refusal PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}"
  "${CMAKE_SOURCE_DIR}/src"
  "${CMAKE_SOURCE_DIR}/lib"
  "${CMAKE_SOURCE_DIR}/engine"
)
target_link_libraries(tst_engine_rename_refusal PRIVATE lerp-files-engine)
target_compile_options(tst_engine_rename_refusal PRIVATE -UNDEBUG -O2)

add_test(NAME engine_rename_refusal COMMAND tst_engine_rename_refusal)
set_tests_properties(engine_rename_refusal PROPERTIES
  ENVIRONMENT "G_DEBUG=fatal-warnings;GIO_USE_VFS=local;LD_PRELOAD=$<TARGET_FILE:rename_flags_unsupported>"
  TIMEOUT 60
)
add_test(NAME engine_posix_rename_einval COMMAND tst_engine_posix_rename)
set_tests_properties(engine_posix_rename_einval PROPERTIES
  ENVIRONMENT "G_DEBUG=fatal-warnings;GIO_USE_VFS=local;LD_PRELOAD=$<TARGET_FILE:rename_flags_unsupported>;LUCIOLE_TEST_RENAME_ERROR=EINVAL"
  TIMEOUT 60
)
add_test(NAME engine_posix_rename_enosys COMMAND tst_engine_posix_rename)
set_tests_properties(engine_posix_rename_enosys PROPERTIES
  ENVIRONMENT "G_DEBUG=fatal-warnings;GIO_USE_VFS=local;LD_PRELOAD=$<TARGET_FILE:rename_flags_unsupported>;LUCIOLE_TEST_RENAME_ERROR=ENOSYS"
  TIMEOUT 60
)

# End-to-end Qt6 + QEventDispatcherGlib + FileEngine + FileTypes safety test
add_executable(tst_files_facade
  files_facade_test.cpp
)
target_compile_features(tst_files_facade PRIVATE cxx_std_23)
target_include_directories(tst_files_facade PRIVATE
  "${CMAKE_SOURCE_DIR}/src"
  "${CMAKE_SOURCE_DIR}/core"
)
target_link_libraries(tst_files_facade PRIVATE lerp-files-core Lerp::Kit Qt6::Core)
target_compile_options(tst_files_facade PRIVATE -Wall -Wextra -UNDEBUG -O2)
add_test(NAME files_facade COMMAND tst_files_facade)
set_tests_properties(files_facade PROPERTIES
  ENVIRONMENT "G_DEBUG=fatal-warnings;GIO_USE_VFS=local"
  TIMEOUT 60
)
