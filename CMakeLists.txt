# VOT: перевод видео с озвучкой Яндекса. Приложение для Windows на C++20.
# Целевая поставка — MSVC, x64:
#   cmake -S . -B build -G "Visual Studio 17 2022" -A x64
#   cmake --build build --config Release
#   python scripts/run_tests.py --no-build --config Release
cmake_minimum_required(VERSION 3.20)
project(VOT VERSION 0.1.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release)
endif()
# Переносимая поставка без распространяемых библиотек времени выполнения.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_library(vot_core STATIC
  src/core/core.cpp
  src/media/media.cpp
  src/results/results.cpp
  src/jobs/batch.cpp
  src/jobs/source_videos.cpp
  src/jobs/journal.cpp
  src/jobs/settings.cpp)
find_package(Threads REQUIRED)
target_link_libraries(vot_core PUBLIC Threads::Threads)

if(WIN32)
  target_sources(vot_core PRIVATE src/core/platform_win32.cpp)
  target_compile_definitions(vot_core PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
  target_link_libraries(vot_core PUBLIC bcrypt crypt32 shell32)
else()
  # Сборка ядра вне Windows нужна только для тестов.
  target_sources(vot_core PRIVATE src/core/platform_posix.cpp)
  target_link_libraries(vot_core PUBLIC ${CMAKE_DL_LIBS})
endif()

if(MSVC)
  target_compile_options(vot_core PUBLIC /utf-8 /W4 /permissive- /EHsc)
  target_compile_definitions(vot_core PUBLIC _CRT_SECURE_NO_WARNINGS)
else()
  target_compile_options(vot_core PUBLIC -Wall -Wextra)
  if(MINGW)
    # Поставка не должна зависеть от DLL компилятора.
    target_link_options(vot_core PUBLIC -static -municode)
  endif()
endif()

# libcurl для служебных запросов. Исходники загружаются при настройке и сверяются по SHA-256.
# На Windows TLS даёт Schannel; вне Windows сборка нужна только для тестов и собирается без TLS.
include(FetchContent)
set(BUILD_CURL_EXE OFF CACHE BOOL "" FORCE)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
set(BUILD_STATIC_LIBS ON CACHE BOOL "" FORCE)
set(BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(BUILD_LIBCURL_DOCS OFF CACHE BOOL "" FORCE)
set(BUILD_MISC_DOCS OFF CACHE BOOL "" FORCE)
set(ENABLE_CURL_MANUAL OFF CACHE BOOL "" FORCE)
set(CURL_DISABLE_INSTALL ON CACHE BOOL "" FORCE)
set(HTTP_ONLY ON CACHE BOOL "" FORCE)
set(CURL_USE_LIBPSL OFF CACHE BOOL "" FORCE)
set(CURL_USE_LIBSSH2 OFF CACHE BOOL "" FORCE)
set(USE_NGHTTP2 OFF CACHE BOOL "" FORCE)
set(USE_LIBIDN2 OFF CACHE BOOL "" FORCE)
set(CURL_ZLIB OFF CACHE STRING "" FORCE)
set(CURL_BROTLI OFF CACHE STRING "" FORCE)
set(CURL_ZSTD OFF CACHE STRING "" FORCE)
if(WIN32)
  set(CURL_USE_SCHANNEL ON CACHE BOOL "" FORCE)
  set(ENABLE_UNICODE ON CACHE BOOL "" FORCE)
  set(CURL_STATIC_CRT ON CACHE BOOL "" FORCE)
else()
  set(CURL_ENABLE_SSL OFF CACHE BOOL "" FORCE)
endif()
set(VOT_BUILD_TESTING ${BUILD_TESTING})
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
FetchContent_Declare(curl
  URL https://github.com/curl/curl/releases/download/curl-8_17_0/curl-8.17.0.tar.xz
  URL_HASH SHA256=955f6e729ad6b3566260e8fef68620e76ba3c31acf0a18524416a185acf77992
  DOWNLOAD_EXTRACT_TIMESTAMP ON)
FetchContent_MakeAvailable(curl)
if(DEFINED VOT_BUILD_TESTING AND NOT "${VOT_BUILD_TESTING}" STREQUAL "")
  set(BUILD_TESTING ${VOT_BUILD_TESTING} CACHE BOOL "" FORCE)
else()
  set(BUILD_TESTING ON CACHE BOOL "" FORCE)
endif()

add_library(vot_accounts STATIC
  src/network/transport.cpp
  src/network/curl_transport.cpp
  src/network/relay.cpp
  src/accounts/accounts.cpp)
target_link_libraries(vot_accounts PUBLIC vot_core PRIVATE CURL::libcurl)
if(WIN32)
  target_link_libraries(vot_accounts PUBLIC ws2_32)
endif()

# Движок перевода — отдельный модуль с C ABI (src/provider/vot_engine.h): его можно заменить, не трогая программу.
add_library(vot-engine SHARED src/provider/engine.cpp src/provider/protocol.cpp)
target_compile_definitions(vot-engine PRIVATE VOT_ENGINE_BUILD)
set_target_properties(vot-engine PROPERTIES PREFIX "" CXX_VISIBILITY_PRESET hidden)
if(MSVC)
  target_compile_options(vot-engine PRIVATE /utf-8 /W4 /permissive- /EHsc)
elseif(MINGW)
  target_link_options(vot-engine PRIVATE -static)
endif()

# Сторона программы: загрузка движка и протокол для сверки в тестах.
add_library(vot_provider STATIC
  src/provider/engine_host.cpp
  src/provider/protocol.cpp
  src/provider/limiter.cpp
  src/provider/dubbing.cpp)
target_link_libraries(vot_provider PUBLIC vot_accounts)
if(NOT WIN32)
  target_link_libraries(vot_provider PUBLIC ${CMAKE_DL_LIBS})
endif()
add_dependencies(vot_provider vot-engine)

# Проверка новой версии приложения: последний релиз репозитория на GitHub сравнивается с версией этой сборки.
# Репозиторий задаётся при сборке: -DVOT_REPOSITORY=владелец/имя. Пустое значение — проверять негде.
set(VOT_REPOSITORY "" CACHE STRING "Репозиторий приложения на GitHub: владелец/имя")
add_library(vot_updates STATIC src/updates/updates.cpp)
target_link_libraries(vot_updates PUBLIC vot_provider)
target_compile_definitions(vot_updates PRIVATE VOT_REPOSITORY="${VOT_REPOSITORY}" VOT_VERSION="${PROJECT_VERSION}")

# Переводы интерфейса: разбор файлов языков и подстановка, без Win32 (нужны окну и проверкам).
add_library(vot_i18n STATIC src/i18n/catalog.cpp)
if(MSVC)
  target_compile_options(vot_i18n PRIVATE /utf-8 /W4 /permissive- /EHsc)
else()
  target_compile_options(vot_i18n PRIVATE -Wall -Wextra)
endif()

add_executable(vot-cli src/cli/main.cpp src/cli/options.cpp)
target_link_libraries(vot-cli PRIVATE vot_provider)

if(WIN32)
  add_executable(VOT WIN32 src/desktop/main.cpp src/desktop/ui.cpp src/desktop/app.rc)
  target_link_libraries(VOT PRIVATE vot_updates vot_i18n comctl32 ole32 shell32 uuid gdiplus uxtheme gdi32 dwmapi)
  # Файлы языков вшиваются в программу как ресурсы: изменение любого из них пересобирает ресурсы.
  file(GLOB VOT_LANGUAGES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/desktop/lang/*.txt")
  set_source_files_properties(src/desktop/app.rc PROPERTIES OBJECT_DEPENDS "${VOT_LANGUAGES}")
  if(MSVC)
    # CMake сам объединяет манифест с порождённым компоновщиком.
    target_sources(VOT PRIVATE src/desktop/app.manifest)
  else()
    set_source_files_properties(src/desktop/app.rc PROPERTIES COMPILE_DEFINITIONS VOT_EMBED_MANIFEST)
  endif()
endif()

include(CTest)
# Сбрасываем пути от прежних конфигураций, включая сборки с отключёнными тестами.
set(vot_test_locations "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/vot-test-runner")
file(GLOB vot_previous_locations LIST_DIRECTORIES false "${vot_test_locations}/vot-tests*.path")
if(vot_previous_locations)
  file(REMOVE ${vot_previous_locations})
endif()
if(BUILD_TESTING)
  add_executable(vot-tests tests/runner.cpp tests/tests.cpp tests/batch_tests.cpp
    tests/accounts_tests.cpp tests/provider_tests.cpp
    tests/dubbing_tests.cpp tests/stage4_tests.cpp tests/target_tests.cpp tests/i18n_tests.cpp
    tests/auto_tests.cpp tests/updates_tests.cpp tests/source_videos_tests.cpp)
  target_link_libraries(vot-tests PRIVATE vot_updates vot_i18n)
  target_compile_definitions(vot-tests PRIVATE VOT_LANGUAGES="${CMAKE_SOURCE_DIR}/src/desktop/lang")
  # Подмена cloudflared для проверок публикации звука без выхода в сеть.
  add_executable(fake-cloudflared tests/fake_cloudflared.cpp)
  if(MINGW)
    target_link_options(fake-cloudflared PRIVATE -static)
  endif()
  # Проверки этапа 4 запускают консольную программу из того же каталога.
  add_dependencies(vot-tests fake-cloudflared vot-cli)
  target_compile_definitions(vot-tests PRIVATE VOT_FIXTURES="${CMAKE_SOURCE_DIR}/tests/fixtures")

  get_property(vot_multi_config GLOBAL PROPERTY GENERATOR_IS_MULTI_CONFIG)
  set(vot_test_name "vot-tests")
  if(vot_multi_config)
    string(APPEND vot_test_name "-$<CONFIG>")
  endif()
  file(GENERATE OUTPUT "${vot_test_locations}/${vot_test_name}.path" CONTENT "$<TARGET_FILE:vot-tests>\n")

  # Python нужен для прогона, поэтому сборка остаётся доступной и без него.
  find_package(Python3 3.8 QUIET COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    set(vot_test_sources "${vot_test_locations}/${vot_test_name}.sources")
    file(GENERATE OUTPUT "${vot_test_sources}"
      CONTENT "$<JOIN:$<TARGET_GENEX_EVAL:vot-tests,$<TARGET_PROPERTY:vot-tests,SOURCES>>,\n>\n"
      TARGET vot-tests)
    add_custom_target(vot-check-test-sources
      COMMAND "${Python3_EXECUTABLE}" -X utf8 -B
        "${CMAKE_CURRENT_SOURCE_DIR}/scripts/check_test_sources.py"
        "${CMAKE_CXX_SOURCE_FILE_EXTENSIONS}" "${vot_test_sources}"
      COMMENT "Проверка состава цели vot-tests" VERBATIM)
    add_dependencies(vot-tests vot-check-test-sources)
  else()
    set(Python3_EXECUTABLE python)
  endif()
  add_test(NAME vot-tests COMMAND "${Python3_EXECUTABLE}" -B "${CMAKE_SOURCE_DIR}/scripts/run_tests.py"
    --no-build --build-dir "${CMAKE_CURRENT_BINARY_DIR}" --config "$<CONFIG>")
endif()
