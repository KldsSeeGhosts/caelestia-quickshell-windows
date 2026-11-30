cmake_minimum_required(VERSION 3.20)
project(quickshell VERSION "0.3.2" LANGUAGES CXX C)

set(UNRELEASED_FEATURES)

set(QT_MIN_VERSION "6.6.0")
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(QS_BUILD_OPTIONS "")

function(boption VAR NAME DEFAULT)
	option(${VAR} ${NAME} ${DEFAULT})
	message(STATUS "  ${NAME}: ${${VAR}}")
	string(APPEND QS_BUILD_OPTIONS "\\n  ${NAME}: ${${VAR}}")
	set(QS_BUILD_OPTIONS "${QS_BUILD_OPTIONS}" PARENT_SCOPE)
endfunction()

set(DISTRIBUTOR "Unset" CACHE STRING "Distributor")
string(APPEND QS_BUILD_OPTIONS "  Distributor: ${DISTRIBUTOR}")

message(STATUS "Quickshell configuration")
message(STATUS "  Distributor: ${DISTRIBUTOR}")
boption(NO_PCH "Disable precompiled headers (dev)" OFF)
boption(BUILD_TESTING "Build tests (dev)" OFF)
if (BUILD_TESTING AND NOT WIN32)
	message(FATAL_ERROR
		"The public test suite currently requires Windows. "
		"Configure with -DBUILD_TESTING=OFF to build on other platforms.")
endif()
boption(ASAN "ASAN (dev)" OFF) # note: better output with gcc than clang
boption(FRAME_POINTERS "Keep Frame Pointers (dev)" ${ASAN})

boption(SOCKETS "Unix Sockets" ON)
boption(WINDOWS_BACKEND "Windows backend" "${WIN32}")
if (WINDOWS_BACKEND AND NOT WIN32)
	message(FATAL_ERROR "WINDOWS_BACKEND can only be enabled when building for Windows.")
endif()
if (WINDOWS_BACKEND)
	boption(CRASH_HANDLER "Crash Handling" ON)
else()
	set(CRASH_HANDLER OFF)
endif()

include(cmake/install-qml-module.cmake)
include(cmake/util.cmake)

if (MSVC)
	add_compile_options(/W4 -Wno-vla-cxx-extension -Wno-clang-cl-pch)
	add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
else()
	add_compile_options(-Wall -Wextra -Wno-vla-cxx-extension)
endif()

add_compile_options(-fno-strict-overflow)

if (FRAME_POINTERS)
	add_compile_options(-fno-omit-frame-pointer)
endif()

if (ASAN)
	add_compile_options(-fsanitize=address)
	add_link_options(-fsanitize=address)
endif()

# nix workaround
if (CMAKE_EXPORT_COMPILE_COMMANDS)
	set(CMAKE_CXX_STANDARD_INCLUDE_DIRECTORIES ${CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES})
endif()

if (NOT CMAKE_BUILD_TYPE)
	message(STATUS "CMAKE_BUILD_TYPE unset, defaulting to Debug.")
	set(CMAKE_BUILD_TYPE Debug)
endif()

set(QT_FPDEPS Gui Qml Quick QuickControls2 Widgets ShaderTools)
set(QT_PRIVDEPS QuickPrivate)

include(cmake/pch.cmake)

if (SOCKETS OR WINDOWS_BACKEND)
	list(APPEND QT_FPDEPS Network)
endif()

find_package(Qt6 REQUIRED COMPONENTS ${QT_FPDEPS})

# In Qt 6.10, private dependencies are required to be explicit,
# but they could not be explicitly depended on prior to 6.9.
if (Qt6_VERSION VERSION_GREATER_EQUAL "6.9.0")
	set(QT_NO_PRIVATE_MODULE_WARNING ON)
	find_package(Qt6 REQUIRED COMPONENTS ${QT_PRIVDEPS})
endif()

set(CMAKE_AUTOUIC OFF)
qt_standard_project_setup(REQUIRES 6.6)
set(QT_QML_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/qml_modules)

add_subdirectory(src)

if (BUILD_TESTING)
	# Register the public Windows fixtures at the root so the documented
	# ctest --test-dir <build> command discovers them. Test-only definitions
	# remain private to fixture targets; production targets are unchanged.
	enable_testing()
	add_subdirectory(src/windows/test windows-tests)
endif()

if (NOT WIN32)
	install(CODE "
		execute_process(
			COMMAND ${CMAKE_COMMAND} -E create_symlink \
			${CMAKE_INSTALL_FULL_BINDIR}/quickshell \$ENV{DESTDIR}${CMAKE_INSTALL_FULL_BINDIR}/qs
		)
	")

	install(
		FILES ${CMAKE_SOURCE_DIR}/assets/org.quickshell.desktop
		DESTINATION ${CMAKE_INSTALL_DATADIR}/applications
	)

	install(
		FILES ${CMAKE_SOURCE_DIR}/assets/quickshell.svg
		DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
		RENAME org.quickshell.svg
	)
endif()
