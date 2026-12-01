# SPDX-License-Identifier: GPL-3.0-or-later
cmake_minimum_required(VERSION 3.20)
project(chengyin-fcitx5 VERSION 0.1.0 LANGUAGES C CXX)
include(GNUInstallDirs)
include(CTest)
find_package(Fcitx5Core 5.1 REQUIRED)
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(CHENGYIN_GLIB REQUIRED IMPORTED_TARGET glib-2.0)
# Modern StandardPaths SDK headers use std::span even for consumers which
# only call the older subset of the API.
if(Fcitx5Core_VERSION VERSION_GREATER_EQUAL 5.1.13 AND
   (NOT CMAKE_CXX_STANDARD OR CMAKE_CXX_STANDARD LESS 20))
  set(CMAKE_CXX_STANDARD 20)
  set(CMAKE_CXX_STANDARD_REQUIRED ON)
endif()

# Fcitx exports no version macro to the preprocessor, so the source cannot tell
# the two incompatible StandardPath generations apart on its own. Encode the
# numeric form CMake already knows (5.1.12 -> 50112) for engine.cpp's #if.
if(NOT Fcitx5Core_VERSION)
  message(FATAL_ERROR "Fcitx5Core reports no version; cannot pick the StandardPath API generation")
endif()
string(REPLACE "." ";" CHENGYIN_FCITX_VERSION_PARTS "${Fcitx5Core_VERSION}")
list(GET CHENGYIN_FCITX_VERSION_PARTS 0 CHENGYIN_FCITX_VERSION_MAJOR)
list(GET CHENGYIN_FCITX_VERSION_PARTS 1 CHENGYIN_FCITX_VERSION_MINOR)
list(LENGTH CHENGYIN_FCITX_VERSION_PARTS CHENGYIN_FCITX_VERSION_COUNT)
if(CHENGYIN_FCITX_VERSION_COUNT GREATER 2)
  list(GET CHENGYIN_FCITX_VERSION_PARTS 2 CHENGYIN_FCITX_VERSION_PATCH)
else()
  set(CHENGYIN_FCITX_VERSION_PATCH 0)
endif()
math(EXPR CHENGYIN_FCITX_VERSION
  "${CHENGYIN_FCITX_VERSION_MAJOR} * 10000 + ${CHENGYIN_FCITX_VERSION_MINOR} * 100 + ${CHENGYIN_FCITX_VERSION_PATCH}")
get_filename_component(CHENGYIN_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(CHENGYIN_RUST_LIBRARY "${CHENGYIN_ROOT}/target/release/libchengyin_ime.a" CACHE FILEPATH "Rust static library")
if(NOT EXISTS "${CHENGYIN_RUST_LIBRARY}")
  message(FATAL_ERROR "Run cargo build --release -p chengyin-ffi before CMake")
endif()
# dictionary_loader has no Fcitx dependency; it lives in platforms/common so the
# IBus engine reuses the same loading semantics.
set(CHENGYIN_COMMON_DIR "${CHENGYIN_ROOT}/platforms/common")
# The regression test copies this lexicon to a private path, so it can exercise
# the full-vocabulary default without writing to an installed file.
set(CHENGYIN_TEST_DICTIONARY "${CHENGYIN_ROOT}/data/daily.tsv")
# The Secret Service is where the WebDAV password lives (stage 2, MYS-3170). Without its
# development files the sync options are still compiled in and the credential store reports
# "this build cannot store a password", which is better than a module that fails to load.
pkg_check_modules(CHENGYIN_LIBSECRET QUIET IMPORTED_TARGET libsecret-1)
add_library(chengyin-engine STATIC engine.cpp profile_store.cpp secret_service_store.cpp
  "${CHENGYIN_COMMON_DIR}/dictionary_loader.cpp"
  "${CHENGYIN_COMMON_DIR}/sync_host.cpp"
  "${CHENGYIN_COMMON_DIR}/sync_settings.cpp"
  "${CHENGYIN_COMMON_DIR}/webdav_sync.cpp"
  "${CHENGYIN_COMMON_DIR}/webdav_crypto.cpp"
  "${CHENGYIN_COMMON_DIR}/webdav_curl.cpp")
set_target_properties(chengyin-engine PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_compile_features(chengyin-engine PUBLIC cxx_std_17)
target_link_libraries(chengyin-engine PUBLIC PkgConfig::CHENGYIN_GLIB)
if(TARGET PkgConfig::CHENGYIN_LIBSECRET)
  target_compile_definitions(chengyin-engine PRIVATE CHENGYIN_HAVE_LIBSECRET)
  target_link_libraries(chengyin-engine PUBLIC PkgConfig::CHENGYIN_LIBSECRET)
else()
  message(STATUS "libsecret not found; the Fcitx sync options cannot store a password")
endif()
# libcurl is the Linux HTTPS transport. A distribution without it keeps the sync options but
# every round reports "no HTTPS transport in this build".
pkg_check_modules(CHENGYIN_SYNC_CURL QUIET IMPORTED_TARGET libcurl)
if(TARGET PkgConfig::CHENGYIN_SYNC_CURL)
  target_link_libraries(chengyin-engine PUBLIC PkgConfig::CHENGYIN_SYNC_CURL)
endif()
target_include_directories(chengyin-engine PUBLIC "${CHENGYIN_ROOT}/include" "${CHENGYIN_COMMON_DIR}" "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_definitions(chengyin-engine PRIVATE CHENGYIN_FCITX_VERSION=${CHENGYIN_FCITX_VERSION})
set(CHENGYIN_DICTIONARY_RELEASE "${CHENGYIN_ROOT}/data/dictionary-release.json")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CHENGYIN_DICTIONARY_RELEASE}")
file(READ "${CHENGYIN_DICTIONARY_RELEASE}" CHENGYIN_RELEASE_JSON)
string(JSON CHENGYIN_BUNDLED_DICTIONARY_REVISION GET "${CHENGYIN_RELEASE_JSON}" revision)
string(JSON CHENGYIN_PACKAGED_BINARY_SHA256 GET "${CHENGYIN_RELEASE_JSON}" files "daily.mswydict" sha256)
target_compile_definitions(chengyin-engine PRIVATE
  CHENGYIN_BUNDLED_DICTIONARY_REVISION=${CHENGYIN_BUNDLED_DICTIONARY_REVISION})
# Packaging mode. A distribution install ships the full lexicon and compiles its
# installed location in as the default, so a fresh user needs no manual step. Both
# halves derive from this one switch, so the path the module loads and the file
# that gets installed cannot drift apart. A plain source build leaves it off and
# keeps the bundled demo dictionary.
set(CHENGYIN_PACKAGED_DATA OFF CACHE BOOL
  "Install the full lexicon and make it the default for new profiles")
if(CHENGYIN_PACKAGED_DATA)
  set(CHENGYIN_LEXICON_DIR "${CMAKE_INSTALL_DATADIR}/chengyin")
  set(CHENGYIN_DEFAULT_DICTIONARY_PATH "${CMAKE_INSTALL_FULL_DATADIR}/chengyin/daily.tsv")
  set(CHENGYIN_PACKAGED_BINARY_PATH "${CMAKE_INSTALL_FULL_DATADIR}/chengyin/daily.mswydict")
  foreach(_file daily.tsv daily.mswydict)
    string(JSON _expected GET "${CHENGYIN_RELEASE_JSON}" files "${_file}" sha256)
    file(SHA256 "${CHENGYIN_ROOT}/data/${_file}" _actual)
    if(NOT _actual STREQUAL _expected)
      message(FATAL_ERROR "Packaged ${_file} does not match the dictionary release")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CHENGYIN_ROOT}/data/${_file}")
  endforeach()
else()
  set(CHENGYIN_DEFAULT_DICTIONARY_PATH "")
  set(CHENGYIN_PACKAGED_BINARY_PATH "")
endif()
# PUBLIC, not PRIVATE: the default argument lives in engine.h, so every unit that
# includes it - including factory.cpp, which builds the addon - must see the same
# value. A PRIVATE definition would leave the plugin on the demo default.
target_compile_definitions(chengyin-engine PUBLIC
  "CHENGYIN_PACKAGED_BINARY_SHA256=\"${CHENGYIN_PACKAGED_BINARY_SHA256}\""
  "CHENGYIN_PACKAGED_BINARY_PATH=\"${CHENGYIN_PACKAGED_BINARY_PATH}\""
  "CHENGYIN_DEFAULT_DICTIONARY_PATH=\"${CHENGYIN_DEFAULT_DICTIONARY_PATH}\"")
target_compile_options(chengyin-engine PRIVATE -Wall -Wextra -Werror)
target_link_libraries(chengyin-engine PUBLIC Fcitx5::Core Fcitx5::Config "${CHENGYIN_RUST_LIBRARY}" Threads::Threads ${CMAKE_DL_LIBS} m)

# `chengyin-sync`: the non-GUI entry point for the sync password (stage 2, MYS-3170). The config
# tool edits the sync options; the password goes straight into the Secret Service from here, so it
# never appears in conf/chengyin.conf, on a command line or in a log.
add_executable(chengyin-sync sync_tool.cpp secret_service_store.cpp
  "${CHENGYIN_COMMON_DIR}/sync_host.cpp"
  "${CHENGYIN_COMMON_DIR}/sync_settings.cpp"
  "${CHENGYIN_COMMON_DIR}/webdav_sync.cpp"
  "${CHENGYIN_COMMON_DIR}/webdav_crypto.cpp"
  "${CHENGYIN_COMMON_DIR}/webdav_curl.cpp")
target_include_directories(chengyin-sync PRIVATE "${CHENGYIN_ROOT}/include" "${CHENGYIN_COMMON_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}")
target_compile_features(chengyin-sync PRIVATE cxx_std_17)
target_compile_options(chengyin-sync PRIVATE -Wall -Wextra -Werror)
if(TARGET PkgConfig::CHENGYIN_LIBSECRET)
  target_compile_definitions(chengyin-sync PRIVATE CHENGYIN_HAVE_LIBSECRET)
  target_link_libraries(chengyin-sync PRIVATE PkgConfig::CHENGYIN_LIBSECRET)
endif()
if(TARGET PkgConfig::CHENGYIN_SYNC_CURL)
  target_link_libraries(chengyin-sync PRIVATE PkgConfig::CHENGYIN_SYNC_CURL)
endif()
target_link_libraries(chengyin-sync PRIVATE "${CHENGYIN_RUST_LIBRARY}" Threads::Threads ${CMAKE_DL_LIBS} m)
install(TARGETS chengyin-sync RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")

add_library(chengyin MODULE factory.cpp)
set_target_properties(chengyin PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden)
target_link_libraries(chengyin PRIVATE chengyin-engine)
target_link_options(chengyin PRIVATE "-Wl,--exclude-libs,ALL" "-Wl,--no-undefined")
set(CHENGYIN_ADDON_DIR "${FCITX_INSTALL_ADDONDIR}" CACHE PATH "Fcitx5 addon directory from distro SDK")
install(TARGETS chengyin LIBRARY DESTINATION "${CHENGYIN_ADDON_DIR}")
install(FILES chengyin-addon.conf DESTINATION "${CMAKE_INSTALL_DATADIR}/fcitx5/addon" RENAME chengyin.conf)
install(FILES chengyin-inputmethod.conf DESTINATION "${CMAKE_INSTALL_DATADIR}/fcitx5/inputmethod" RENAME chengyin.conf)
install(FILES "${CHENGYIN_ROOT}/LICENSE" DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/fcitx5-chengyin" RENAME copyright)
# Debian's install instructions are distribution-specific, so non-Debian packagers
# turn this off and ship their own README instead.
set(CHENGYIN_DEBIAN_README ON CACHE BOOL "Install packaging/debian/README.Debian")
if(CHENGYIN_DEBIAN_README)
  install(FILES "${CHENGYIN_ROOT}/packaging/debian/README.Debian" DESTINATION "${CMAKE_INSTALL_DATADIR}/doc/fcitx5-chengyin")
endif()
if(CHENGYIN_PACKAGED_DATA)
  install(FILES "${CHENGYIN_ROOT}/data/daily.tsv" "${CHENGYIN_ROOT}/data/daily.mswydict"
          DESTINATION "${CHENGYIN_LEXICON_DIR}")
  install(FILES "${CHENGYIN_ROOT}/data/README.md"
          DESTINATION "${CHENGYIN_LEXICON_DIR}" RENAME DICTIONARY.md)
  # Upstream licenses and fixed-revision provenance records: the redistributed
  # lexicon must carry its attribution, and its data license stays separate from
  # the code's GPL-3.0-or-later license.
  foreach(_source jieba rime-pinyin-simp thuocl phrase-pinyin-data)
    install(FILES "${CHENGYIN_ROOT}/data/sources/${_source}/LICENSE"
            DESTINATION "${CHENGYIN_LEXICON_DIR}/licenses" RENAME LICENSE.${_source})
    install(FILES "${CHENGYIN_ROOT}/data/sources/${_source}/SOURCE.json"
            DESTINATION "${CHENGYIN_LEXICON_DIR}/licenses" RENAME SOURCE.${_source}.json)
    install(FILES "${CHENGYIN_ROOT}/data/sources/${_source}/README.md"
            DESTINATION "${CHENGYIN_LEXICON_DIR}/licenses" RENAME README.${_source}.md)
  endforeach()
  # The lexicon path compiled into the module must match what actually landed.
  if(NOT CHENGYIN_DEFAULT_DICTIONARY_PATH STREQUAL "${CMAKE_INSTALL_FULL_DATADIR}/chengyin/daily.tsv")
    message(FATAL_ERROR "packaged default and installed lexicon disagree")
  endif()
endif()

if(CHENGYIN_PACKAGED_DATA)
  configure_file(dictionary_update.py chengyin-dictionary @ONLY)
  configure_file(chengyin-dictionary-update.service.in chengyin-dictionary-update.service @ONLY)
  add_executable(chengyin-dictionary-validate dictionary_validate.cpp)
  target_include_directories(chengyin-dictionary-validate PRIVATE "${CHENGYIN_ROOT}/include")
  target_link_libraries(chengyin-dictionary-validate PRIVATE "${CHENGYIN_RUST_LIBRARY}" Threads::Threads ${CMAKE_DL_LIBS} m)
  install(TARGETS chengyin-dictionary-validate RUNTIME DESTINATION "${CMAKE_INSTALL_LIBEXECDIR}")
  install(PROGRAMS "${CMAKE_CURRENT_BINARY_DIR}/chengyin-dictionary" DESTINATION "${CMAKE_INSTALL_BINDIR}")
  install(FILES "${CMAKE_CURRENT_BINARY_DIR}/chengyin-dictionary-update.service" chengyin-dictionary-update.timer
          DESTINATION lib/systemd/user)
endif()

if(BUILD_TESTING)
  find_package(Python3 REQUIRED COMPONENTS Interpreter)
  if(TARGET chengyin-dictionary-validate)
    set(_subscription_tools "$<TARGET_FILE:chengyin-dictionary-validate>" "${CMAKE_CURRENT_BINARY_DIR}/chengyin-dictionary")
  endif()
  add_test(NAME fcitx5-dictionary-subscription COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_CURRENT_SOURCE_DIR}/test_subscription.py" ${_subscription_tools})
  add_executable(chengyin-fcitx5-test test_engine.cpp)
  target_link_libraries(chengyin-fcitx5-test PRIVATE chengyin-engine)
  target_compile_options(chengyin-fcitx5-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
  add_test(NAME fcitx5-engine COMMAND chengyin-fcitx5-test)
  # The settings-alignment suite (I17). It drives the real Engine through
  # setConfig(), the same entry the config tool uses, and owns its own fixture
  # lexicon written into a private directory.
  add_executable(chengyin-settings-test test_settings.cpp)
  target_link_libraries(chengyin-settings-test PRIVATE chengyin-engine)
  target_compile_options(chengyin-settings-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
  add_test(NAME fcitx5-settings COMMAND chengyin-settings-test)
  # The persistent-learning suite (I19). It drives the real Engine through key
  # events, setConfig() and reloadConfig(), and owns both the lexicon and the
  # profile path it writes to: nothing here resolves into the user's own data
  # directory.
  add_executable(chengyin-learning-test test_learning.cpp)
  target_link_libraries(chengyin-learning-test PRIVATE chengyin-engine)
  target_compile_options(chengyin-learning-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
  add_test(NAME fcitx5-learning COMMAND chengyin-learning-test)
  # It walks several cases, each with a selection loop and a bounded store flush.
  set_tests_properties(fcitx5-learning PROPERTIES TIMEOUT 180)

  # The mode/punctuation suite (I20). It drives the real Engine through key events,
  # setConfig(), reloadConfig() and the two status-area actions, and owns both the
  # lexicon it reads and the profile path it writes.
  add_executable(chengyin-mode-punctuation-test test_mode_punctuation.cpp)
  target_link_libraries(chengyin-mode-punctuation-test PRIVATE chengyin-engine)
  target_compile_options(chengyin-mode-punctuation-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
  add_test(NAME fcitx5-mode-punctuation COMMAND chengyin-mode-punctuation-test)
  set_tests_properties(fcitx5-mode-punctuation PROPERTIES TIMEOUT 120)

  # The two punctuation tables are written out separately, so this is what keeps
  # them from drifting: it compiles both and compares every character and both pair
  # states. It needs no Fcitx, no lexicon and no temporary directory -- just the two
  # pure headers, which is why it can also run as a plain compile-time check on any
  # host that can build this directory at all.
  add_executable(chengyin-punctuation-parity-test test_punctuation_parity.cpp)
  target_include_directories(chengyin-punctuation-parity-test PRIVATE
    "${CHENGYIN_ROOT}/platforms/windows")
  target_compile_options(chengyin-punctuation-parity-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
  add_test(NAME fcitx5-punctuation-parity COMMAND chengyin-punctuation-parity-test)
  set_tests_properties(fcitx5-punctuation-parity PROPERTIES TIMEOUT 15)

  # The desktop sync transport's network-free half (stage 2, MYS-3164). It needs no Fcitx, no
  # lexicon, no temporary profile and no WebDAV server: hash test vectors, URL and directory
  # validation, and the local store's crash-recovery rules. libcurl is required for the Linux
  # transport, so a machine without it skips this target instead of failing the configure.
  pkg_check_modules(CHENGYIN_CURL QUIET IMPORTED_TARGET libcurl)
  if(TARGET PkgConfig::CHENGYIN_CURL)
    add_executable(chengyin-webdav-sync-test
      "${CHENGYIN_ROOT}/tests/webdav_sync_unit.cpp"
      "${CHENGYIN_COMMON_DIR}/webdav_sync.cpp"
      "${CHENGYIN_COMMON_DIR}/webdav_crypto.cpp"
      "${CHENGYIN_COMMON_DIR}/webdav_curl.cpp")
    target_include_directories(chengyin-webdav-sync-test PRIVATE
      "${CHENGYIN_COMMON_DIR}" "${CHENGYIN_ROOT}/include")
    target_compile_features(chengyin-webdav-sync-test PRIVATE cxx_std_17)
    target_link_libraries(chengyin-webdav-sync-test PRIVATE
      "${CHENGYIN_RUST_LIBRARY}" PkgConfig::CHENGYIN_CURL Threads::Threads ${CMAKE_DL_LIBS} m)
    target_compile_options(chengyin-webdav-sync-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    add_test(NAME fcitx5-webdav-sync COMMAND chengyin-webdav-sync-test)
    set_tests_properties(fcitx5-webdav-sync PROPERTIES TIMEOUT 60)
    # The real two-device exchange over an isolated HTTPS server. It starts its own loopback
    # server with a throwaway certificate, so it is a local integration test, not a unit test;
    # it skips (77) when python3, openssl or the curl tooling are absent.
    add_test(NAME fcitx5-webdav-e2e
      COMMAND "${CHENGYIN_ROOT}/tests/webdav_sync_e2e.sh")
    set_tests_properties(fcitx5-webdav-e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 600)
  else()
    message(STATUS "libcurl not found; skipping the desktop WebDAV sync tests")
  endif()

  # The sync integration suite (stage 2, MYS-3170). It drives the real Engine through
  # setConfig() and the real key path, and owns its own lexicon, profile and configuration
  # directory. The credential round trips run against whatever Secret Service the session's
  # bus offers; the suite skips (77) when there is none rather than passing vacuously.
  add_executable(chengyin-sync-test test_sync.cpp)
  target_link_libraries(chengyin-sync-test PRIVATE chengyin-engine)
  target_compile_options(chengyin-sync-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
  add_test(NAME fcitx5-sync COMMAND chengyin-sync-test)
  set_tests_properties(fcitx5-sync PROPERTIES TIMEOUT 180 SKIP_RETURN_CODE 77)

  # The Fcitx half of the native cross-system check (MYS-3179). It is not a CTest of its own: the
  # two desktops have to run against one server and hand their persisted profiles to each other,
  # which the driver script does. Built here so the engine, its real key path and its own sync host
  # are the ones under test, with the same compiler and flags as the plugin.
  add_executable(chengyin-native-fcitx "${CHENGYIN_ROOT}/tests/native_fcitx_sync.cpp")
  target_link_libraries(chengyin-native-fcitx PRIVATE chengyin-engine)
  target_compile_options(chengyin-native-fcitx PRIVATE -Wall -Wextra -Werror -UNDEBUG)

  add_executable(chengyin-reload-test test_dictionary_reload.cpp)
  target_link_libraries(chengyin-reload-test PRIVATE chengyin-engine)
  target_compile_options(chengyin-reload-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
  add_test(NAME fcitx5-dictionary-reload COMMAND chengyin-reload-test)
  # The attached-lexicon suite (I21). It drives the real Engine through setConfig()
  # with a list of extra lexicons, and asserts what that list does: every supported
  # file format is recognised, several entries merge into one lexicon, a disabled
  # entry is neither read nor validated, any enabled entry that fails keeps the
  # previous lexicon and names itself, the 250,000-row and 64-entry ceilings are
  # reported rather than applied silently, and an active composition is untouched.
  add_executable(chengyin-dictionary-library-test test_dictionary_library.cpp)
  target_link_libraries(chengyin-dictionary-library-test PRIVATE chengyin-engine)
  target_compile_options(chengyin-dictionary-library-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
  add_test(NAME fcitx5-dictionary-library COMMAND chengyin-dictionary-library-test)
  # One case builds a 250,000-row lexicon and merges it, which is the slowest step
  # in any suite here; the rest are file-sized.
  set_tests_properties(fcitx5-dictionary-library PROPERTIES TIMEOUT 180)
  add_executable(chengyin-default-dictionary-test test_default_dictionary.cpp)
  target_link_libraries(chengyin-default-dictionary-test PRIVATE chengyin-engine)
  # The regression loads a private copy of the shipped lexicon, so it proves the
  # full-vocabulary default without writing to the installed path.
  target_compile_definitions(chengyin-default-dictionary-test PRIVATE
    "CHENGYIN_TEST_DICTIONARY=\"${CHENGYIN_TEST_DICTIONARY}\"")
  target_compile_options(chengyin-default-dictionary-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
  add_test(NAME fcitx5-default-dictionary COMMAND chengyin-default-dictionary-test)
  set_tests_properties(fcitx5-engine fcitx5-dictionary-reload
    PROPERTIES TIMEOUT 15)
  # The settings suite walks 15 rules forwards and backwards and settles the
  # background lexicon load between saves, so it needs more than the
  # single-behaviour suites do.
  set_tests_properties(fcitx5-settings PROPERTIES TIMEOUT 120)
  set_tests_properties(fcitx5-default-dictionary PROPERTIES TIMEOUT 30)

  # Real-framework integration test. It boots a fcitx::Instance and drives the
  # plugin through the framework's own testing frontend, so it needs the
  # testfrontend/testim addons and the fcitx-utils testing helper. Distributions
  # that do not ship them (some libfcitx5core-dev packages omit the testing
  # modules) must skip this test instead of failing the build: QUIET finds leave
  # the targets undefined, and the test is simply not registered.
  find_package(Fcitx5ModuleTestFrontend QUIET)
  find_package(Fcitx5ModuleTestIM QUIET)
  if(TARGET Fcitx5::Module::TestFrontend AND TARGET Fcitx5::Module::TestIM)
    add_executable(chengyin-instance-test test_instance.cpp)
    target_link_libraries(chengyin-instance-test PRIVATE chengyin-engine
      Fcitx5::Module::TestFrontend Fcitx5::Module::TestIM)
    target_compile_options(chengyin-instance-test PRIVATE -Wall -Wextra -Werror -UNDEBUG)
    # The test stages the addon and input-method registration files itself, but it
    # needs the real ones to copy, and the built addon library to load.
    add_dependencies(chengyin-instance-test chengyin)
    add_test(NAME fcitx5-instance
      COMMAND chengyin-instance-test "${CMAKE_CURRENT_SOURCE_DIR}" "$<TARGET_FILE_DIR:chengyin>")
    set_tests_properties(fcitx5-instance PROPERTIES TIMEOUT 90)
  else()
    message(STATUS
      "Fcitx5 module testing addons not found; skipping the fcitx5-instance integration test")
  endif()

  # Host-side D-Bus driver for the real-daemon end-to-end check (e2e.sh). A test
  # fixture, not an installed product. The client speaks the framework's own
  # org.fcitx.Fcitx.InputMethod1 / InputContext1 interfaces, so it needs GIO but
  # no X client library. A QUIET lookup: a machine without GIO headers only skips
  # the e2e test, which the script reports with exit code 77 anyway.
  find_package(PkgConfig QUIET)
  if(PkgConfig_FOUND)
    pkg_check_modules(GIO QUIET IMPORTED_TARGET gio-2.0)
  endif()
  if(TARGET PkgConfig::GIO AND UNIX AND NOT APPLE)
    add_executable(chengyin-e2e-client e2e_client.c)
    target_link_libraries(chengyin-e2e-client PRIVATE PkgConfig::GIO)
    target_compile_options(chengyin-e2e-client PRIVATE -Wall -Wextra -Werror)
    # The script installs the module into a private DESTDIR and starts a real
    # daemon, so it needs the built plugin first.
    add_dependencies(chengyin-e2e-client chengyin)
    # End to end against a real daemon over D-Bus. The script starts its own
    # private bus, daemon and staged install, and skips (77) when the host has no
    # fcitx5/dbus-daemon or no dbusfrontend addon.
    add_test(NAME fcitx5-e2e
      COMMAND "${CMAKE_CURRENT_SOURCE_DIR}/e2e.sh" "${CMAKE_BINARY_DIR}")
    set_tests_properties(fcitx5-e2e PROPERTIES
      SKIP_RETURN_CODE 77 TIMEOUT 120)
  else()
    message(STATUS "gio-2.0 not found; skipping the fcitx5-e2e daemon test")
  endif()
endif()
