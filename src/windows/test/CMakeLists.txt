cmake_minimum_required(VERSION 3.20)
project(qs_windows_panel_animation_test LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 6.11 REQUIRED COMPONENTS Gui GuiPrivate Quick QuickPrivate QuickControls2 Qml Test Widgets)
qt_standard_project_setup(REQUIRES 6.11)

set(QS_WINDOWS_SRC "${CMAKE_CURRENT_SOURCE_DIR}/..")

# Qt 6.11 lets CMake merge the executable manifest with mt.exe. On current
# Windows builds that merge rewrites trustInfo/requestedExecutionLevel with
# ms_asmv1-prefixed elements and attributes, and the loader then rejects the
# executable with "side-by-side configuration is incorrect". Replace resource
# #1 with a plain asInvoker manifest after every link, so all fixtures below
# start under clang-cl/lld-link without a manual mt step.
set(QS_TEST_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/test-as-invoker.manifest")
# Use the Windows SDK mt.exe, not CMAKE_MT: under clang-cl CMake picks
# llvm-mt, which ignores -outputresource and still exits 0.
set(QS_PF86 "ProgramFiles(x86)")
file(TO_CMAKE_PATH "$ENV{${QS_PF86}}" QS_PF86_DIR)
file(GLOB QS_SDK_BIN_DIRS LIST_DIRECTORIES true "${QS_PF86_DIR}/Windows Kits/10/bin/10.*/x64")
list(SORT QS_SDK_BIN_DIRS COMPARE NATURAL ORDER DESCENDING)
find_program(QS_SDK_MT NAMES mt.exe
	HINTS "$ENV{WindowsSdkVerBinPath}x64" ${QS_SDK_BIN_DIRS}
	NO_DEFAULT_PATH REQUIRED)

# These translation units have compatible definitions across their consumers.
# Each archive contains one source (and its moc, where needed), so linking
# it cannot pull unrelated platform implementations across a fake boundary.
set(QS_SHARED_TEST_SOURCES
	../core/redact ../core/model ../core/qmlscreen ../core/instanceinfo
	activation_policy window_selectors transition_trace input_timing util screen_identity process_launch launch_request
	tiling_scope tiling_layout tiling_persistence system_surface fullscreen_occluders
	layer_rules panel_effects panel_animation startup input_settle
	capture_device capture_format capture_texture
	system/brightness system/gamma services/pipewire/pw_node services/pipewire/pw_types
	services/message_window native_desktop_accessor virtual_desktops desktop_host tiling
	system/network system/network_wifi_item system/clipboard window_stack window_decorations
)
set(QS_SHARED_TEST_MOC_SOURCES
	../core/model ../core/qmlscreen screen_identity startup fullscreen_occluders
	tiling_scope panel_effects virtual_desktops desktop_host tiling
	system/brightness system/gamma system/network system/network_wifi_item
	services/pipewire/pw_node services/pipewire/pw_types system/clipboard window_decorations
)
foreach(source IN LISTS QS_SHARED_TEST_SOURCES)
	string(MAKE_C_IDENTIFIER "fixture_${source}" library)
	get_filename_component(path "${QS_WINDOWS_SRC}/${source}.cpp" ABSOLUTE)
	add_library(${library} STATIC "${path}")
	# Avoid an empty moc translation unit for helpers without QObject classes.
	if(NOT source IN_LIST QS_SHARED_TEST_MOC_SOURCES)
		set_target_properties(${library} PROPERTIES AUTOMOC OFF)
	endif()
	set_target_properties(${library} PROPERTIES AUTOUIC OFF)
	target_compile_definitions(${library} PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
	# All consumers of these sources use precisely this test seam. Stubs remain
	# executable-local. Never reuse these archives in a production target.
	if(source MATCHES "^(native_desktop_accessor|virtual_desktops|desktop_host|system/network|process_launch)$")
		target_compile_definitions(${library} PRIVATE QS_TEST)
	elseif(source MATCHES "^(tiling|window_decorations)$")
		target_compile_definitions(${library} PRIVATE QS_TILING_FAKE_DESKTOP)
	elseif(source STREQUAL "util")
		target_link_libraries(${library} PRIVATE fixture_input_timing)
	endif()
	target_include_directories(${library} PRIVATE "${QS_WINDOWS_SRC}" "${QS_WINDOWS_SRC}/../core")
	target_link_libraries(${library} PRIVATE Qt6::GuiPrivate Qt6::QuickPrivate Qt6::Qml)
	set_property(GLOBAL APPEND PROPERTY QS_SHARED_TEST_PATHS "${path}")
	set_property(GLOBAL APPEND PROPERTY QS_SHARED_TEST_LIBRARIES "${library}")
endforeach()
# runLauncher is a compatibility facade over the bounded scheduler. Keep that
# dependency transitive for every native fixture that links fixture_util.
target_link_libraries(fixture_util PUBLIC fixture_launch_request)
target_link_libraries(fixture_launch_request PRIVATE ole32)
target_link_libraries(fixture_tiling PRIVATE fixture_window_decorations)

function(qs_route_test_sources local_sources shared_libraries)
	get_property(paths GLOBAL PROPERTY QS_SHARED_TEST_PATHS)
	get_property(libraries GLOBAL PROPERTY QS_SHARED_TEST_LIBRARIES)
	set(sources "")
	set(shared "")
	foreach(source IN LISTS ARGN)
		get_filename_component(path "${source}" ABSOLUTE)
		# Also move explicitly listed matching headers to the archive's automoc.
		string(REGEX REPLACE "[.]hpp$" ".cpp" path "${path}")
		list(FIND paths "${path}" index)
		if(index EQUAL -1)
			list(APPEND sources "${source}")
		else()
			list(GET libraries ${index} library)
			list(APPEND shared "${library}")
		endif()
	endforeach()
	list(REMOVE_DUPLICATES shared)
	set(${local_sources} "${sources}" PARENT_SCOPE)
	set(${shared_libraries} "${shared}" PARENT_SCOPE)
endfunction()

function(qs_add_test_executable target)
	qs_route_test_sources(sources shared ${ARGN})
	qt_add_executable(${target} ${sources})
	target_link_libraries(${target} PRIVATE ${shared})
	add_custom_command(TARGET ${target} POST_BUILD
		COMMAND "${QS_SDK_MT}" -nologo -manifest "${QS_TEST_MANIFEST}"
			"-outputresource:$<TARGET_FILE:${target}>;#1"
		COMMENT "Embedding plain asInvoker manifest in ${target}"
		VERBATIM
	)
endfunction()

# Portable fixtures compile as one object library per fixture and link into a
# small set of domain executables instead of one PE image each. This removes
# most link.exe and mt.exe invocations while every fixture keeps its own
# translation units, compile definitions and seam stubs. A suite only shares
# an executable with fixtures whose seam stubs are compatible.
#
# The suite's QTest entry point stays untouched in its cpp; the build defines
# main=run_<suite> for that one file so the domain runner can dispatch to it.
# Precompiled headers are skipped when a compiler launcher (sccache in CI)
# wraps the build: launchers do not see the shared PCH object and would only
# pay for producing it.
option(QS_TESTS_PCH "Precompile shared Qt headers for portable fixture objects" ON)

function(qs_add_portable_suite suite)
	set(target "qs_suite_${suite}")
	qs_route_test_sources(sources shared ${ARGN})
	set(main_source "${suite}_test.cpp")
	if(NOT main_source IN_LIST sources)
		message(FATAL_ERROR "Portable suite '${suite}' needs ${main_source} in its sources")
	endif()
	set_source_files_properties("${main_source}" PROPERTIES
		COMPILE_DEFINITIONS "main=run_${suite}"
		# The entry-point file is the one translation unit whose "main"
		# define differs from the precompiled header's empty definition;
		# keeping it out of PCH silences clang-cl's -Wclang-cl-pch note.
		SKIP_PRECOMPILE_HEADERS ON)
	# MSVC mangles a "char* argv[]" parameter differently from "char** argv"
	# (the array form decorates the top-level pointer as const), so the runner
	# declaration must spell argv the same way the suite's main does.
	# QTEST_*_MAIN expands to "char *argv[]"; handwritten mains here all use
	# "char** argv".
	file(STRINGS "${main_source}" main_line REGEX "int[ \t]+main[ \t]*\\(" LIMIT_COUNT 1)
	if(main_line MATCHES "\\*\\*[ \t]*argv")
		set_property(GLOBAL PROPERTY "QS_SUITE_DECL_${suite}"
			"int run_${suite}(int, char**);")
	else()
		set_property(GLOBAL PROPERTY "QS_SUITE_DECL_${suite}"
			"int run_${suite}(int, char*[]);")
	endif()
	add_library(${target} OBJECT ${sources})
	target_link_libraries(${target} PRIVATE ${shared})
	if(QS_TESTS_PCH AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
		target_precompile_headers(${target} PRIVATE
			<qcoreapplication.h> <qstring.h> <qtest.h>)
	endif()
endfunction()

# Each named fixture starts with <name>_test.cpp. List extra sources and
# settings here; only the archives above can replace an explicit source.
# Runtime tier assignment stays separate from how a fixture is linked.
function(qs_windows_test kind name)
	cmake_parse_arguments(PARSE_ARGV 2 T "WIN32_DEFS;WINDOWS_INCLUDE" ""
		"SOURCES;DEFINITIONS;INCLUDES;LIBRARIES;ENVIRONMENT")
	if(T_UNPARSED_ARGUMENTS OR T_KEYWORDS_MISSING_VALUES)
		message(FATAL_ERROR "Invalid fixture arguments for '${name}': ${ARGN}")
	endif()
	if(kind STREQUAL "PORTABLE")
		if(T_ENVIRONMENT)
			message(FATAL_ERROR "Set portable fixture '${name}' environment after runner registration")
		endif()
		set(target "qs_suite_${name}")
		qs_add_portable_suite(${name} "${name}_test.cpp" ${T_SOURCES})
	elseif(kind STREQUAL "EXECUTABLE")
		set(target "${name}_test")
		qs_add_test_executable(${target} "${name}_test.cpp" ${T_SOURCES})
		add_test(NAME ${name} COMMAND ${target})
		if(T_ENVIRONMENT)
			set_tests_properties(${name} PROPERTIES ENVIRONMENT "${T_ENVIRONMENT}")
		endif()
	else()
		message(FATAL_ERROR "Unknown fixture kind '${kind}' for '${name}'")
	endif()
	if(T_WIN32_DEFS)
		list(APPEND T_DEFINITIONS NOMINMAX WIN32_LEAN_AND_MEAN)
	endif()
	if(T_WINDOWS_INCLUDE)
		list(PREPEND T_INCLUDES "${QS_WINDOWS_SRC}")
	endif()
	if(T_DEFINITIONS)
		target_compile_definitions(${target} PRIVATE ${T_DEFINITIONS})
	endif()
	if(T_INCLUDES)
		target_include_directories(${target} PRIVATE ${T_INCLUDES})
	endif()
	target_link_libraries(${target} PRIVATE ${T_LIBRARIES})
endfunction()

# Links the named portable suite object libraries into one domain executable
# and registers a CTest entry per suite: <exe> --suite <name> [qtest args].
# Suites in SKIP_REGISTER are registered by hand (extra arguments, env).
function(qs_add_portable_runner target)
	cmake_parse_arguments(R "" "" "SUITES;SKIP_REGISTER;EXTRA_OBJECTS" ${ARGN})
	set(QS_RUNNER_DECLS "")
	set(QS_RUNNER_ROWS "")
	foreach(suite IN LISTS R_SUITES)
		get_property(decl GLOBAL PROPERTY "QS_SUITE_DECL_${suite}")
		if(NOT decl)
			message(FATAL_ERROR "Portable suite '${suite}' has no recorded entry-point declaration")
		endif()
		string(APPEND QS_RUNNER_DECLS "${decl}\n")
		string(APPEND QS_RUNNER_ROWS "\t{\"${suite}\", run_${suite}},\n")
	endforeach()
	set(runner_source "${CMAKE_CURRENT_BINARY_DIR}/${target}_main.cpp")
	configure_file(portable_runner.cpp.in "${runner_source}" @ONLY)
	qs_add_test_executable(${target} "${runner_source}")
	target_link_libraries(${target} PRIVATE qs_portable_common)
	foreach(object IN LISTS R_EXTRA_OBJECTS)
		target_link_libraries(${target} PRIVATE ${object})
	endforeach()
	foreach(suite IN LISTS R_SUITES)
		target_link_libraries(${target} PRIVATE "qs_suite_${suite}")
		if(NOT suite IN_LIST R_SKIP_REGISTER)
			add_test(NAME ${suite} COMMAND ${target} --suite ${suite})
		endif()
	endforeach()
endfunction()

# Every portable runner resolves the logging-category hook to this one stub.
add_library(qs_portable_common OBJECT portable_common_stubs.cpp)
target_compile_definitions(qs_portable_common PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(qs_portable_common PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(qs_portable_common PRIVATE Qt6::Core)

qs_windows_test(PORTABLE wallpaper_target WIN32_DEFS
	SOURCES ${QS_WINDOWS_SRC}/system/wallpaper_worker.cpp
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Gui Qt6::Test ole32 user32
)
# wallpaper_worker.cpp corrupts the process heap at teardown when clang-cl
# compiles it against the suite precompiled header (verified: the same object
# without PCH exits cleanly and every TestWallpaperTarget slot passes).
# Keep that one translation unit out of PCH.
set_source_files_properties(${QS_WINDOWS_SRC}/system/wallpaper_worker.cpp PROPERTIES SKIP_PRECOMPILE_HEADERS ON)

qs_windows_test(PORTABLE screen_identity WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/screen_identity.cpp
		${QS_WINDOWS_SRC}/../core/qmlscreen.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	LIBRARIES Qt6::GuiPrivate Qt6::Qml Qt6::Test user32
)

# The monitor keeps a QPointer to its QScreen because a hot-unplug destroys the
# screen before the topology timer removes the monitor. This fixture destroys a
# fake screen and calls both readers; without the guard they dereference freed
# memory. No HyprlandIpc singleton is constructed, so no desktop is observed.
qs_windows_test(PORTABLE hyprland_monitor WIN32_DEFS WINDOWS_INCLUDE
	INCLUDES "${QS_WINDOWS_SRC}/hyprland"
	SOURCES
		hyprland_monitor_test_stubs.cpp
		${QS_WINDOWS_SRC}/hyprland/monitor.cpp
		${QS_WINDOWS_SRC}/hyprland/monitor.hpp
		${QS_WINDOWS_SRC}/hyprland/workspace.hpp
		${QS_WINDOWS_SRC}/../core/model.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
		${QS_WINDOWS_SRC}/fullscreen_occluders.cpp
		${QS_WINDOWS_SRC}/screen_identity.cpp
		${QS_WINDOWS_SRC}/activation_policy.cpp
		${QS_WINDOWS_SRC}/util.cpp
	LIBRARIES Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 dwmapi advapi32 ole32
)

qs_windows_test(PORTABLE panel_animation WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/panel_animation.cpp
		${QS_WINDOWS_SRC}/panel_effects.cpp
		${QS_WINDOWS_SRC}/layer_rules.cpp
	DEFINITIONS
		QS_WINDOWS_SHADER_SOURCE="${QS_WINDOWS_SRC}/shaders/panel_effect.frag"
		QS_WINDOWS_SHADER_QSB="${QS_WINDOWS_SRC}/shaders/panel_effect.frag.qsb"
	LIBRARIES Qt6::Quick Qt6::Qml Qt6::Test Qt6::GuiPrivate
)

qt_add_resources(qs_suite_panel_animation "panel-effects"
	PREFIX "/Quickshell/Windows"
	BASE ${QS_WINDOWS_SRC}
	FILES ${QS_WINDOWS_SRC}/shaders/panel_effect.frag.qsb
)

qs_windows_test(PORTABLE screenshot_jobs
	SOURCES
		${QS_WINDOWS_SRC}/system/screenshot_jobs.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	INCLUDES ${QS_WINDOWS_SRC}/system
	LIBRARIES Qt6::Gui Qt6::Test
)

# The listing runs on a worker and answers through listDirFinished. An offline
# file stands in for a cloud placeholder: it is still listed, marked onDisk
# false, so the UI can skip its thumbnail until it is opened.
qs_windows_test(PORTABLE fs_utils WIN32_DEFS
	SOURCES ${QS_WINDOWS_SRC}/system/fs_utils.cpp
	INCLUDES ${QS_WINDOWS_SRC}/system
	LIBRARIES Qt6::Core Qt6::Qml Qt6::Test
)

find_package(Qt6 REQUIRED COMPONENTS Network)
qs_windows_test(PORTABLE ipc_limits LIBRARIES Qt6::Core Qt6::Network Qt6::Test)

# The crash handler relaunch switch. Only the environment contract is read:
# no crash is triggered and no process is started.
qs_windows_test(PORTABLE crash_relaunch_policy WIN32_DEFS WINDOWS_INCLUDE LIBRARIES Qt6::Core Qt6::Test)
qs_windows_test(PORTABLE crash_retention WIN32_DEFS LIBRARIES Qt6::Core Qt6::Test)
# Compile the production integration too, without starting a shell or linking
# the command handlers' generation/runtime dependencies into this fixture.
add_library(ipc_compile_check OBJECT ${QS_WINDOWS_SRC}/../ipc/ipc.cpp)
target_link_libraries(ipc_compile_check PRIVATE Qt6::Quick Qt6::Network)

# Capture color policy: one explicit 8-bit SDR format through the WGC frame
# pool, the shared texture and the Qt consumer, with the tested SDR fallback.
# No capture session and no desktop is observed.
qs_windows_test(EXECUTABLE capture_format WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/capture_format.cpp
		${QS_WINDOWS_SRC}/capture_texture.cpp
	LIBRARIES Qt6::Gui Qt6::GuiPrivate Qt6::Quick Qt6::QuickPrivate Qt6::Test d3d11 windowsapp ole32
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)

# Capture device recovery: a removal reported by the device or by a capture call
# releases the device, and the next request creates one. The factory and the
# removal probe are injected, so no GPU reset is needed.
qs_windows_test(EXECUTABLE capture_device WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOWS_SRC}/capture_device.cpp
	LIBRARIES Qt6::Core Qt6::Test d3d11 windowsapp ole32
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)

# Synthetic FP16 frames through the production shader on D3D11 WARP.
qs_windows_test(EXECUTABLE capture_color WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOWS_SRC}/capture_color.cpp
	LIBRARIES Qt6::Gui Qt6::Test d3d11 dxgi user32
)

# The real VideoNode from video_wallpaper.cpp, compiled in as one unit because
# the node lives in an unnamed namespace. A never-shown render-control window
# supplies the Direct3D 11 scene graph; synthetic shared frames replace the
# decoder. A replaced import must survive the swap. No media or desktop is used.
qs_windows_test(EXECUTABLE video_node WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/video_wallpaper.hpp
		${QS_WINDOWS_SRC}/capture.cpp
		${QS_WINDOWS_SRC}/capture.hpp
		${QS_WINDOWS_SRC}/capture_color.cpp
		${QS_WINDOWS_SRC}/capture_device.cpp
		${QS_WINDOWS_SRC}/capture_format.cpp
		${QS_WINDOWS_SRC}/capture_texture.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	INCLUDES ${CMAKE_CURRENT_BINARY_DIR} ${CMAKE_CURRENT_BINARY_DIR}/video_node_moc
	LIBRARIES
		Qt6::Gui Qt6::GuiPrivate Qt6::Quick Qt6::QuickPrivate Qt6::Qml Qt6::Test d3d11 windowsapp ole32
		dxgi user32 mfplat mf mfuuid oleaut32
	ENVIRONMENT QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=rhi
)
qt_generate_moc(${QS_WINDOWS_SRC}/video_wallpaper.cpp
	${CMAKE_CURRENT_BINARY_DIR}/video_wallpaper.moc TARGET video_node_test)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/video_node_moc)
qt_generate_moc(${QS_WINDOWS_SRC}/capture.cpp
	${CMAKE_CURRENT_BINARY_DIR}/video_node_moc/capture.moc TARGET video_node_test)
qt_generate_moc(${QS_WINDOWS_SRC}/capture.hpp
	${CMAKE_CURRENT_BINARY_DIR}/video_node_moc/moc_capture.cpp TARGET video_node_test)
target_sources(video_node_test PRIVATE
	${CMAKE_CURRENT_BINARY_DIR}/video_wallpaper.moc
	${CMAKE_CURRENT_BINARY_DIR}/video_node_moc/capture.moc
	${CMAKE_CURRENT_BINARY_DIR}/video_node_moc/moc_capture.cpp
)

# The redaction helper itself: salted, per-process and opaque.
qs_windows_test(PORTABLE redaction WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOWS_SRC}/../core/redact.cpp
	LIBRARIES Qt6::Core Qt6::Test
)

# The central log-sink scrubber: profile paths and the account name never reach
# a sink verbatim.
qs_windows_test(PORTABLE log_scrub WIN32_DEFS
	SOURCES ${QS_WINDOWS_SRC}/../core/logscrub.cpp
	INCLUDES ${QS_WINDOWS_SRC}/../core
	LIBRARIES Qt6::Core Qt6::Test
)

# Source guard: no MAC-like literal or raw user/device/app identifier may be
# streamed to a log from src/windows, src/core or src/io. Snippet fixtures pin
# the identifiers the audit found, so a new unsafe log statement fails the
# backend suite without a live desktop.
get_filename_component(QS_BACKEND_SRC "${QS_WINDOWS_SRC}/../.." ABSOLUTE)
qs_windows_test(PORTABLE log_redaction_guard WIN32_DEFS
	DEFINITIONS QS_WINDOWS_SRC="${QS_WINDOWS_SRC}" QS_BACKEND_SRC="${QS_BACKEND_SRC}"
	LIBRARIES Qt6::Core Qt6::Test
)
qs_windows_test(PORTABLE supervisor_protocol LIBRARIES Qt6::Test)
qs_windows_test(EXECUTABLE render_probe LIBRARIES Qt6::Quick Qt6::Test
	ENVIRONMENT QT_QPA_PLATFORM=offscreen QT_QUICK_BACKEND=software)

qs_windows_test(PORTABLE tiling_layout WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/tiling_layout.cpp
		${QS_WINDOWS_SRC}/tiling_persistence.cpp
	LIBRARIES Qt6::Core Qt6::Test
)

# Workspace/resize/pin argument parsing and the pin dispatch seam. No HWND,
# tracker, tiler or desktop access. Monitor-focus selection and activation
# fixtures also use only a command-local monitor view and fake tracked windows.
qs_windows_test(PORTABLE dispatcher WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/hyprland/dispatcher_args.hpp
		${QS_WINDOWS_SRC}/hyprland/pin_support.hpp
		${QS_WINDOWS_SRC}/hyprland/monitor_focus.hpp
		${QS_WINDOWS_SRC}/hyprland/window_cycle.hpp
	LIBRARIES Qt6::Core Qt6::Test
)

# Command parsing, clean launch fallback, elevation and packaged app metadata.
# These slots never create or shell-execute a child process.
qs_windows_test(PORTABLE process_launch WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/process_launch.cpp
		${QS_WINDOWS_SRC}/launch_request.cpp
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Core Qt6::Test ole32 oleaut32 shell32
)

# Launch admission, duplicate refusal, queue expiry and helper replacement use
# blocked in-process gates plus copies of this fixture as controlled child
# processes. They never call Explorer or ShellExecute.
qs_windows_test(PORTABLE launch_request WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/launch_request.cpp
		${QS_WINDOWS_SRC}/process_launch.cpp
	LIBRARIES Qt6::Core Qt6::Test ole32 oleaut32 shell32 windowsapp runtimeobject
)

qs_windows_test(PORTABLE app_actions WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		app_actions_test_stubs.cpp
		${QS_WINDOWS_SRC}/system/app_actions.cpp
		${QS_WINDOWS_SRC}/system/app_actions.hpp
		${QS_WINDOWS_SRC}/../core/desktopentry.hpp
		${QS_WINDOWS_SRC}/../core/model.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Core Qt6::Gui Qt6::Quick Qt6::Qml Qt6::Test shell32 ole32 user32 advapi32
)

qs_windows_test(PORTABLE dispatch_refusal WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/hyprland/dispatcher_actions.cpp
		${QS_WINDOWS_SRC}/window_action_refusal.cpp
		${QS_WINDOWS_SRC}/window_tracker.hpp
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Core Qt6::Gui Qt6::Test user32
)

qs_windows_test(PORTABLE hyprland_qml WIN32_DEFS WINDOWS_INCLUDE
	INCLUDES "${QS_WINDOWS_SRC}/hyprland"
	SOURCES
		hyprland_qml_test_stubs.cpp
		${QS_WINDOWS_SRC}/hyprland/qml.cpp
		${QS_WINDOWS_SRC}/hyprland/qml.hpp
		${QS_WINDOWS_SRC}/hyprland/connection.hpp
		${QS_WINDOWS_SRC}/hyprland/monitor.hpp
		${QS_WINDOWS_SRC}/hyprland/workspace.hpp
		${QS_WINDOWS_SRC}/hyprland/pin_support.hpp
		${QS_WINDOWS_SRC}/accessor_state.hpp
		${QS_WINDOWS_SRC}/window_tracker.hpp
		${QS_WINDOWS_SRC}/window_action_refusal.cpp
		${QS_WINDOWS_SRC}/screen_identity.cpp
		${QS_WINDOWS_SRC}/../core/model.cpp
		${QS_WINDOWS_SRC}/../core/qmlscreen.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Core Qt6::Gui Qt6::Qml Qt6::Test user32
)

# Compile the native dispatcher and toplevel adaptors too: the pure fixture
# above deliberately does not link their platform singletons or execute activation.
add_library(dispatcher_compile_check OBJECT
	${QS_WINDOWS_SRC}/hyprland/dispatcher.cpp
	${QS_WINDOWS_SRC}/hyprland/dispatcher_actions.cpp
)
target_compile_definitions(dispatcher_compile_check PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(dispatcher_compile_check PRIVATE Qt6::Quick Qt6::Qml)

add_library(toplevel_compile_check OBJECT
	${QS_WINDOWS_SRC}/wayland/toplevel.cpp
	${QS_WINDOWS_SRC}/hyprland/hyprland_toplevel.cpp
	${QS_WINDOWS_SRC}/hyprland/qml.cpp
)
target_compile_definitions(toplevel_compile_check PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(toplevel_compile_check PRIVATE ${QS_WINDOWS_SRC} "${QS_WINDOWS_SRC}/hyprland")
target_link_libraries(toplevel_compile_check PRIVATE Qt6::Quick Qt6::Qml)

add_library(process_launch_compile_check OBJECT ${QS_WINDOWS_SRC}/process_launch.cpp)
target_compile_definitions(process_launch_compile_check PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(process_launch_compile_check PRIVATE Qt6::Core)

add_library(app_actions_compile_check OBJECT ${QS_WINDOWS_SRC}/system/app_actions.cpp)
target_compile_definitions(app_actions_compile_check PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(app_actions_compile_check PRIVATE ${QS_WINDOWS_SRC})
target_link_libraries(app_actions_compile_check PRIVATE Qt6::Quick Qt6::Qml)

# Compile the real launch translation unit with the generated build constant
# supplied by the test build. It is not linked into a fixture.
find_package(CLI11 CONFIG QUIET)
set(CLI11_INCLUDE_DIR "" CACHE PATH "Directory containing CLI/CLI.hpp (header-only CLI11)")
if (NOT TARGET CLI11::CLI11 AND CLI11_INCLUDE_DIR)
	add_library(CLI11::CLI11 INTERFACE IMPORTED)
	target_include_directories(CLI11::CLI11 INTERFACE "${CLI11_INCLUDE_DIR}")
endif()
if (TARGET CLI11::CLI11)
	file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/launch-build/build.hpp" "#pragma once\n#define CRASH_HANDLER 0\n")
	add_library(launch_compile_check OBJECT ${QS_WINDOWS_SRC}/../launch/launch.cpp)
	target_compile_definitions(launch_compile_check PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
	target_include_directories(launch_compile_check PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/launch-build")
	target_link_libraries(launch_compile_check PRIVATE Qt6::Quick Qt6::QuickControls2 Qt6::Widgets Qt6::Qml CLI11::CLI11)
else()
	message(WARNING "CLI11 was not found; launch_compile_check is disabled")
endif()

# Compile the native persistence integration, but never run it. Runtime
# tiling fixtures below keep the full Win32/desktop boundary replaced.
add_library(tiling_compile_check OBJECT ${QS_WINDOWS_SRC}/tiling.cpp)
target_compile_definitions(tiling_compile_check PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(tiling_compile_check PRIVATE Qt6::Quick Qt6::Qml)

# Policy and telemetry seams only: no HWND, no tracker, no desktop access.
qs_windows_test(PORTABLE tiling_observability WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/tiling_scope.cpp
		${QS_WINDOWS_SRC}/window_selectors.cpp
	LIBRARIES Qt6::Core Qt6::Test
)

# Real manager and layout engine, compiled against the fake desktop boundary.
# Never link native window_tracker/virtual_desktops/util into this executable.
# Manager tests use a QPA test screen, drag tests cover preview and commit,
# and reload tests check the process-lifetime manager across QQmlEngines.
foreach(suite IN ITEMS tiling_manager tiling_drag tiling_reload tiling_motion dispatcher_tiling)
	qs_windows_test(PORTABLE ${suite} WIN32_DEFS WINDOWS_INCLUDE
		SOURCES
			${QS_WINDOWS_SRC}/tiling_persistence.cpp
			${QS_WINDOWS_SRC}/tiling.cpp
			${QS_WINDOWS_SRC}/transition_trace.cpp
			${QS_WINDOWS_SRC}/../core/redact.cpp
			${QS_WINDOWS_SRC}/tiling.hpp
			${QS_WINDOWS_SRC}/tiling_scope.cpp
			${QS_WINDOWS_SRC}/window_selectors.cpp
			${QS_WINDOWS_SRC}/tiling_layout.cpp
		DEFINITIONS QS_TILING_FAKE_DESKTOP
		LIBRARIES Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Test
	)
endforeach()

qs_windows_test(PORTABLE window_decorations WIN32_DEFS
	SOURCES ${QS_WINDOWS_SRC}/window_decorations.cpp
	LIBRARIES Qt6::Gui Qt6::Test
)

qs_windows_test(PORTABLE pw_audio_control WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/services/pipewire/pw_node.cpp
		${QS_WINDOWS_SRC}/services/pipewire/pw_types.cpp
		${QS_WINDOWS_SRC}/services/pipewire/policy_config.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	INCLUDES ${QS_WINDOWS_SRC}/services/pipewire
	LIBRARIES Qt6::Qml Qt6::Test ole32
)

qs_windows_test(PORTABLE upower_status WIN32_DEFS
	SOURCES ${QS_WINDOWS_SRC}/services/upower/device.cpp
	INCLUDES ${QS_WINDOWS_SRC}/services/upower
	LIBRARIES Qt6::Qml Qt6::Test
)

# Pairing request args, completion ordering and radio results use fakes through
# production seams. The full backend is compiled, but no backend thread starts
# and no WinRT device is touched at runtime.
qs_windows_test(PORTABLE bt_pairing_policy WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/bluetooth/pairing_policy.cpp
		${QS_WINDOWS_SRC}/bluetooth/device.cpp
		${QS_WINDOWS_SRC}/bluetooth/adapter.cpp
		${QS_WINDOWS_SRC}/bluetooth/bluetooth.cpp
		${QS_WINDOWS_SRC}/bluetooth/bt_backend.cpp
		${QS_WINDOWS_SRC}/bluetooth/bt_worker.cpp
		${QS_WINDOWS_SRC}/bluetooth/ks_audio.cpp
		${QS_WINDOWS_SRC}/bluetooth/device_class.cpp
		${QS_WINDOWS_SRC}/startup.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
		${QS_WINDOWS_SRC}/../core/model.cpp
	INCLUDES ${QS_WINDOWS_SRC}/bluetooth ${QS_WINDOWS_SRC}/../core
	LIBRARIES Qt6::Quick Qt6::Qml Qt6::Test windowsapp runtimeobject ole32 uuid
)

# No DLL and no keyboard hook: the test injects a fake accessor table and a
# recording chord sender. Production code must refuse desktop control without
# the accessor instead of synthesizing a Ctrl+Win chord.
qs_windows_test(PORTABLE virtual_desktops WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/native_desktop_accessor.cpp
		${QS_WINDOWS_SRC}/services/message_window.cpp
		${QS_WINDOWS_SRC}/virtual_desktops.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
		${QS_WINDOWS_SRC}/accessor_state.hpp
		${QS_WINDOWS_SRC}/desktop_index.hpp
		${QS_WINDOWS_SRC}/hyprland/pin_support.hpp
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Gui Qt6::Qml Qt6::Test ole32
)

# Exercise the real core runtime-path implementation in separate processes so
# each failure case gets fresh directory state and an isolated working folder.
qs_windows_test(PORTABLE runtime_paths WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/../core/paths.cpp
		${QS_WINDOWS_SRC}/../core/instanceinfo.cpp
		${QS_WINDOWS_SRC}/../core/winfilelock.cpp
	LIBRARIES Qt6::Core Qt6::Test
)

qs_windows_test(PORTABLE object_model
	SOURCES ${QS_WINDOWS_SRC}/../core/model.cpp
	LIBRARIES Qt6::Qml Qt6::Test
)

qs_windows_test(PORTABLE lazyloader
	SOURCES
		lazyloader_test_stubs.cpp
		${QS_WINDOWS_SRC}/../core/lazyloader.cpp
		${QS_WINDOWS_SRC}/../core/incubator.cpp
		${QS_WINDOWS_SRC}/../core/reload.hpp
	LIBRARIES Qt6::QuickPrivate Qt6::Qml Qt6::Test
)

# Generates a real bundle with this Qt's qmlcachegen, then loads and damages it.
find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(QS_TOOLS "${CMAKE_CURRENT_SOURCE_DIR}/../../../tools")
qs_windows_test(PORTABLE qmlcache
	SOURCES
		${QS_WINDOWS_SRC}/../core/qmlcache.cpp
		${QS_WINDOWS_SRC}/../core/qsintercept.cpp
		${QS_WINDOWS_SRC}/../core/qsintercept.hpp
	DEFINITIONS
		QS_TEST_PYTHON="${Python3_EXECUTABLE}"
		QS_TEST_GENERATOR="${QS_TOOLS}/qmlcache-bundle.py"
		QS_TEST_QMLCACHEGEN="$<TARGET_FILE:Qt6::qmlcachegen>"
	LIBRARIES Qt6::QmlPrivate Qt6::Network Qt6::Test
)

qs_windows_test(PORTABLE scriptmodel
	SOURCES ${QS_WINDOWS_SRC}/../core/scriptmodel.cpp
	LIBRARIES Qt6::Qml Qt6::Test
)

# A console-only copy of the fixture is the daemon child. It never starts qs,
# initializes GUI providers or touches the desktop.
qs_windows_test(EXECUTABLE daemon_handshake WIN32_DEFS
	SOURCES ${QS_WINDOWS_SRC}/../launch/daemon_win.cpp
	LIBRARIES Qt6::Core Qt6::Test
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)

enable_testing()

qs_windows_test(EXECUTABLE appbar_call WIN32_DEFS
	LIBRARIES Qt6::Gui Qt6::Test user32
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)

qs_windows_test(EXECUTABLE tray_hook WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/services/systray/hook.cpp
		${QS_WINDOWS_SRC}/services/systray/tray_reorder.cpp
		${QS_WINDOWS_SRC}/util.cpp
	DEFINITIONS QS_TRAY_HOOK_TEST
	LIBRARIES Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 shell32 gdi32 advapi32 dwmapi ole32
)

# The tray host watches each icon owner's process instead of polling every
# 10 s. The helper owns a window and dies without NIM_DELETE, so the fixture
# sees whether the icon is removed from the process signal alone.
qs_add_test_executable(tray_owner_helper tray_owner_helper.cpp)
target_compile_definitions(tray_owner_helper PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(tray_owner_helper PRIVATE user32)

qs_windows_test(EXECUTABLE tray_host WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/services/systray/host.cpp
		${QS_WINDOWS_SRC}/services/systray/item.cpp
		${QS_WINDOWS_SRC}/supervisor_bridge.cpp
		${QS_WINDOWS_SRC}/../core/imageprovider.cpp
	DEFINITIONS QS_TEST QS_TRAY_HOST_TEST
	LIBRARIES Qt6::Gui Qt6::GuiPrivate Qt6::Quick Qt6::Qml Qt6::Test user32 shell32 version
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)
add_dependencies(tray_host_test tray_owner_helper)

qs_windows_test(EXECUTABLE tray_notify WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOWS_SRC}/services/systray/seed.cpp
	LIBRARIES Qt6::Gui Qt6::Test user32 ole32
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)

# Production manager/window-callback routing with fake platform registration
# and shell services. Never installs a hook or injects desktop input.
qs_windows_test(PORTABLE hotkeys_routing WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/hotkeys.hpp
		${QS_WINDOWS_SRC}/input_mask.hpp
		${QS_WINDOWS_SRC}/system/keyboard.hpp
		${QS_WINDOWS_SRC}/input_settle.cpp
		${QS_WINDOWS_SRC}/activation_policy.cpp
		${QS_WINDOWS_SRC}/process_launch.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	LIBRARIES Qt6::Quick Qt6::Qml Qt6::Test user32 ole32 oleaut32 shell32
)

# Target selection, read-only KLID/name resolution and switch result codes.
# The production name source is included with ActivateKeyboardLayout renamed,
# so a regression that activates a layout fails the read-only assertion.
qs_windows_test(EXECUTABLE keyboard_layout WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOWS_SRC}/system/registry_util.cpp
	LIBRARIES Qt6::Core Qt6::Test ole32 oleaut32 shlwapi advapi32 dwmapi user32 uuid
)

qs_windows_test(PORTABLE keyboard_hook WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/input_mask.hpp
		${QS_WINDOWS_SRC}/input_timing.cpp
	DEFINITIONS QS_ELEVATED_HELPER_CLIENT QS_TEST
	LIBRARIES Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 advapi32
)

# Opt-in content-free input timing instrumentation: exercises the real hook
# callback, hook recovery state machine, foreground attach/detach escalation,
# and GUI heartbeat monitor against fake Win32 calls and a synthetic clock.
qs_windows_test(PORTABLE input_timing WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/input_timing.cpp
		${QS_WINDOWS_SRC}/input_mask.hpp
		${QS_WINDOWS_SRC}/activation_policy.cpp
	DEFINITIONS QS_TEST
	LIBRARIES
		fixture_launch_request Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 advapi32 dwmapi ole32
)

qs_windows_test(PORTABLE input_settings WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/input_mask.hpp
		${QS_WINDOWS_SRC}/system/input_settings.hpp
	DEFINITIONS QS_TEST
	LIBRARIES
		fixture_activation_policy fixture_input_timing fixture_launch_request fixture_window_selectors
		Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 advapi32 dwmapi ole32
)

qs_windows_test(EXECUTABLE native_lifetime WIN32_DEFS
	SOURCES ${QS_WINDOWS_SRC}/services/message_window.cpp
	LIBRARIES Qt6::Core Qt6::Test user32
)

qs_windows_test(PORTABLE mpris_status
	SOURCES ${QS_WINDOWS_SRC}/services/mpris/backend_status.hpp
	INCLUDES ${QS_WINDOWS_SRC}/services/mpris
	LIBRARIES Qt6::Core Qt6::Test
)

# Notification-mirror consent fixtures. The WinRT listener, app activation and
# window lookup are faked through the ToastListenerSeam / NotificationServer
# test seams, so nothing here prompts, activates an app or removes a real
# Windows notification. The link shims in the test replace the platform
# singletons the notification sources reference.
# QS_NOTIFICATION_TEST_SEAMS compiles the bus class/mutex override into the
# server sources of this target only. No production target defines it, so a
# release build has no way to redirect where notification content is forwarded.
qs_windows_test(EXECUTABLE notification_mirror_consent WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/services/notifications/notification.cpp
		${QS_WINDOWS_SRC}/services/notifications/notify_send.cpp
		${QS_WINDOWS_SRC}/services/notifications/server.cpp
		${QS_WINDOWS_SRC}/services/notifications/session_bus_lock.cpp
		${QS_WINDOWS_SRC}/services/notifications/toast_mirror.cpp
		${QS_WINDOWS_SRC}/services/notifications/toast_worker.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
		${CMAKE_CURRENT_SOURCE_DIR}/../../core/instanceinfo.cpp
		${CMAKE_CURRENT_SOURCE_DIR}/../../core/model.cpp
		${CMAKE_CURRENT_SOURCE_DIR}/../../core/retainable.cpp
	DEFINITIONS QS_NOTIFICATION_TEST_SEAMS
	LIBRARIES Qt6::Quick Qt6::Qml Qt6::Gui Qt6::Test windowsapp runtimeobject
)

qs_windows_test(PORTABLE mpris_art_cache WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/services/mpris/art_cache.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	INCLUDES ${QS_WINDOWS_SRC}/services/mpris
	LIBRARIES Qt6::Gui Qt6::Test windowsapp runtimeobject
)

# Media app identity is resolved at runtime: a packaged inbox AUMID through
# AppInfo, a desktop executable through its AppsFolder item or version
# resources. The executable AUMID and window fallback cases run the real alias
# lookup against the real desktop entry scan. The fixture only reads shell
# metadata; it never starts a session.
qs_windows_test(EXECUTABLE mpris_app_identity WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/desktopentry_backend.cpp
		${QS_WINDOWS_SRC}/process_launch.cpp
		${QS_WINDOWS_SRC}/launch_request.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
		${QS_WINDOWS_SRC}/services/mpris/app_identity.cpp
	INCLUDES ${QS_WINDOWS_SRC}/services/mpris
	LIBRARIES Qt6::Core Qt6::Gui Qt6::Qml Qt6::Test shell32 ole32 windowsapp runtimeobject
)

# A windowless child records the exact launch after the fixture rewrites a
# shortcut in its private test directory. The existing shell helper runs as-is.
add_executable(desktopentry_receipt WIN32 desktopentry_receipt.cpp)
target_link_libraries(desktopentry_receipt PRIVATE shell32)
qs_windows_test(EXECUTABLE desktopentry_launch WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/desktopentry_backend.cpp
		${QS_WINDOWS_SRC}/process_launch.cpp
		${QS_WINDOWS_SRC}/launch_request.cpp
		${QS_WINDOWS_SRC}/system/app_actions.cpp
		${QS_WINDOWS_SRC}/../core/backgroundpool.cpp
		${QS_WINDOWS_SRC}/../core/desktopentry.cpp
		${QS_WINDOWS_SRC}/../core/desktopentrymonitor.cpp
		${QS_WINDOWS_SRC}/../core/wintreewatcher.cpp
		${QS_WINDOWS_SRC}/../core/model.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	WINDOWS_INCLUDE
	LIBRARIES Qt6::Core Qt6::Gui Qt6::Quick Qt6::Qml Qt6::Test shell32 ole32 oleaut32 uuid advapi32 windowsapp runtimeobject
)
add_dependencies(desktopentry_launch_test desktopentry_receipt)

# The real desktop entry manager and directory watches over a fake catalog in a
# temporary directory. The Start menu and the Apps folder are never read.
qs_windows_test(EXECUTABLE desktopentry_monitor WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/../core/backgroundpool.cpp
		${QS_WINDOWS_SRC}/../core/desktopentry.cpp
		${QS_WINDOWS_SRC}/../core/desktopentry.hpp
		${QS_WINDOWS_SRC}/../core/desktopentrymonitor.cpp
		${QS_WINDOWS_SRC}/../core/wintreewatcher.cpp
		${QS_WINDOWS_SRC}/../core/model.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	LIBRARIES Qt6::Core Qt6::Gui Qt6::Quick Qt6::Qml Qt6::Test
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)

qs_windows_test(PORTABLE transition_trace WIN32_DEFS
	SOURCES ${QS_WINDOWS_SRC}/transition_trace.cpp
	LIBRARIES Qt6::Core Qt6::Test
)

# Pure system-surface classification over Windows window metadata. The fixture
# uses the real class and style observations but never needs the live desktop,
# a foreground change or an AppBar registration.
qs_windows_test(EXECUTABLE system_surface WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/system_surface.cpp
		${QS_WINDOWS_SRC}/window_selectors.cpp
	LIBRARIES Qt6::Core Qt6::Test user32 dwmapi
)

# The foreground observer's raw event stream. The fixture supplies a fake
# tracker and fake window identities, so no hook, foreground change or live
# desktop is needed; the production observer source is still compiled as-is.
qs_windows_test(PORTABLE foreground_observer WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/foreground_observer.cpp
		${QS_WINDOWS_SRC}/foreground_observer.hpp
		${QS_WINDOWS_SRC}/window_tracker.hpp
	LIBRARIES Qt6::Core Qt6::Gui Qt6::Qml Qt6::Test user32
)

# The activation policy's pure handoff decision and a source guard over the
# activation path. No window, foreground change, input or timer is involved.
qs_windows_test(PORTABLE activation_policy WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOWS_SRC}/activation_policy.cpp
	DEFINITIONS QS_WINDOWS_SRC="${QS_WINDOWS_SRC}"
	LIBRARIES Qt6::Core Qt6::Test user32
)

# Pure pending-open state machine for ABN_FULLSCREENAPP. No HWND, tracker,
# panel or desktop state is needed.
qs_windows_test(PORTABLE fullscreen_app_state WIN32_DEFS WINDOWS_INCLUDE LIBRARIES Qt6::Core Qt6::Test)

qs_windows_test(PORTABLE panel_topmost WINDOWS_INCLUDE LIBRARIES Qt6::Core Qt6::Test)

qs_windows_test(PORTABLE panel_focus_style WINDOWS_INCLUDE LIBRARIES Qt6::Core Qt6::Test)

qs_windows_test(PORTABLE power_profiles WIN32_DEFS
	SOURCES ${QS_WINDOWS_SRC}/services/upower/powerprofiles.cpp
	INCLUDES ${QS_WINDOWS_SRC}/services/upower
	LIBRARIES Qt6::Qml Qt6::Test
)

qs_windows_test(PORTABLE brightness_route WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/screen_identity.cpp
		${QS_WINDOWS_SRC}/system/brightness.cpp
		${QS_WINDOWS_SRC}/system/gamma.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	LIBRARIES Qt6::Gui Qt6::Qml Qt6::Test user32 gdi32 dxva2 wbemuuid ole32 oleaut32 powrprof
)

# Portable refusal policy for privileged window actions. The fixture checks the
# structured reason and silence rules without owning or messaging a real window.
qs_windows_test(PORTABLE window_action WIN32_DEFS WINDOWS_INCLUDE LIBRARIES Qt6::Gui Qt6::Test user32)

# Two synthetic monitors with the same vendor/model label. Brightness and gamma
# route by the persistent target identity, never by the label. The fixture
# injects the native brightness backend and gamma calls.
qs_windows_test(PORTABLE display_identity WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/screen_identity.cpp
		${QS_WINDOWS_SRC}/system/brightness.cpp
		${QS_WINDOWS_SRC}/system/gamma.cpp
		${QS_WINDOWS_SRC}/../core/qmlscreen.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	LIBRARIES
		Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 gdi32 dxva2 wbemuuid ole32 oleaut32 powrprof
)

# The real gamma state machine runs with injected Create/Get/Set/Delete calls.
# The fixture never instantiates the native brightness backend or a QML shell.

set(QS_DESKTOP_HOST_FIXTURE_SOURCES
	${QS_WINDOWS_SRC}/desktop_host.cpp
	${QS_WINDOWS_SRC}/desktop_host.hpp
	${QS_WINDOWS_SRC}/activation_policy.cpp
	${QS_WINDOWS_SRC}/util.cpp
	${QS_WINDOWS_SRC}/appbar.hpp
)

# The #220 handback and the #214 visibility rule against temporary windows, in
# three processes: this test is the shell, a copy owns the host window and
# another owns the wallpaper window and restacks, hides and shows it, so
# isOwnProcessWindow() sees a real external owner and the host-scoped hooks are
# as blind as in production. Nothing touches Explorer's Progman/WorkerW.
qs_windows_test(EXECUTABLE desktop_zorder WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_DESKTOP_HOST_FIXTURE_SOURCES}
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 advapi32 dwmapi ole32
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)

# Owns a private desktop and never switches to it. No input-desktop windows,
# Explorer lookup or desktop-wide hooks are used.
qs_windows_test(EXECUTABLE desktop_underlay WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_DESKTOP_HOST_FIXTURE_SOURCES}
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 gdi32 advapi32 dwmapi ole32
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)

# #214 P2: a hidden WinPanelWindow keeps its QQuickWindow and HWND
# (deleteOnInvisible is false), and a later host replacement re-embeds it.
# Re-embedding must not reveal the hidden panel. The fixture instantiates the
# production panel graph, so it needs a native HWND and runs on the Windows QPA
# instead of the offscreen one. The stubs keep the QML engine, desktop accessor
# and drag paths out of the fixture. Nothing touches Explorer's desktop.
qs_windows_test(EXECUTABLE panel_hidden_reembed WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		panel_hidden_reembed_test_stubs.cpp
		${QS_WINDOWS_SRC}/panel_window.cpp
		${QS_WINDOWS_SRC}/panel_window.hpp
		${QS_WINDOWS_SRC}/appbar.cpp
		${QS_WINDOWS_SRC}/supervisor_bridge.cpp
		${QS_WINDOWS_SRC}/appbar.hpp
		${QS_WINDOWS_SRC}/blur.cpp
		${QS_WINDOWS_SRC}/blur.hpp
		${QS_WINDOWS_SRC}/blur_shapes.cpp
		${QS_WINDOWS_SRC}/input_mask.cpp
		${QS_WINDOWS_SRC}/input_mask.hpp
		${QS_WINDOWS_SRC}/panel_animation.cpp
		${QS_WINDOWS_SRC}/panel_animation.hpp
		${QS_WINDOWS_SRC}/panel_effects.cpp
		${QS_WINDOWS_SRC}/panel_effects.hpp
		${QS_WINDOWS_SRC}/panel_pin_state.hpp
		${QS_WINDOWS_SRC}/panel_topmost.hpp
		${QS_WINDOWS_SRC}/layer_rules.cpp
		${QS_WINDOWS_SRC}/fullscreen_occluders.cpp
		${QS_WINDOWS_SRC}/screen_identity.cpp
		${QS_WINDOWS_SRC}/screen_identity.hpp
		${QS_WINDOWS_SRC}/startup.cpp
		${QS_WINDOWS_SRC}/system_surface.cpp
		${QS_WINDOWS_SRC}/system_surface.hpp
		${QS_WINDOWS_SRC}/transition_trace.cpp
		${QS_WINDOWS_SRC}/virtual_desktops.cpp
		${QS_WINDOWS_SRC}/virtual_desktops.hpp
		${QS_WINDOWS_SRC}/window_tracker.cpp
		${QS_WINDOWS_SRC}/window_action_refusal.cpp
		${QS_WINDOWS_SRC}/window_tracker.hpp
		${QS_WINDOWS_SRC}/window_selectors.cpp
		${QS_WINDOWS_SRC}/window_selectors.hpp
		${QS_WINDOWS_SRC}/native_desktop_accessor.cpp
		${QS_WINDOWS_SRC}/native_desktop_accessor.hpp
		${QS_WINDOWS_SRC}/accessor_state.hpp
		${QS_WINDOWS_SRC}/services/message_window.cpp
		${QS_WINDOWS_SRC}/services/message_window.hpp
		${QS_WINDOWS_SRC}/desktop_host.cpp
		${QS_WINDOWS_SRC}/desktop_host.hpp
		${QS_WINDOWS_SRC}/activation_policy.cpp
		${QS_WINDOWS_SRC}/util.cpp
		${QS_WINDOWS_SRC}/../core/reload.hpp
		${QS_WINDOWS_SRC}/../core/qmlscreen.cpp
		${QS_WINDOWS_SRC}/../core/qmlscreen.hpp
		${QS_WINDOWS_SRC}/../core/region.cpp
		${QS_WINDOWS_SRC}/../core/types.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
		${QS_WINDOWS_SRC}/../window/proxywindow.cpp
		${QS_WINDOWS_SRC}/../window/proxywindow.hpp
		${QS_WINDOWS_SRC}/../window/windowinterface.cpp
		${QS_WINDOWS_SRC}/../window/windowinterface.hpp
		${QS_WINDOWS_SRC}/../window/panelinterface.cpp
		${QS_WINDOWS_SRC}/../window/panelinterface.hpp
	DEFINITIONS QS_TEST
	INCLUDES ${QS_WINDOWS_SRC}/.. ${QS_WINDOWS_SRC}/../core ${QS_WINDOWS_SRC}/../window
	LIBRARIES
		Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Quick Qt6::QuickPrivate Qt6::Test user32 advapi32 dwmapi
		ole32 oleaut32 shell32 shlwapi gdi32 windowsapp runtimeobject CoreMessaging
	ENVIRONMENT QT_QPA_PLATFORM=windows
)

qs_windows_test(PORTABLE native_desktop_recovery WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOWS_SRC}/native_desktop_accessor.cpp
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Gui Qt6::Qml Qt6::Test ole32
)

qs_windows_test(PORTABLE pw_session_worker WIN32_DEFS
	SOURCES
		${QS_WINDOWS_SRC}/services/pipewire/pw_session_worker.cpp
		${QS_WINDOWS_SRC}/services/pipewire/pw_node.cpp
		${QS_WINDOWS_SRC}/services/pipewire/pw_types.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	INCLUDES ${QS_WINDOWS_SRC}/services/pipewire
	LIBRARIES Qt6::Qml Qt6::Test ole32
)

qs_windows_test(PORTABLE idle_request WIN32_DEFS LIBRARIES Qt6::Core Qt6::Test)

qs_windows_test(PORTABLE desktop_embedding LIBRARIES Qt6::Core Qt6::Test)

# An app launch blocked forever must not keep the process alive after main
# returns: launches use runLauncher's pool, which nothing waits for at exit.
qs_windows_test(PORTABLE launcher_exit WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/util.cpp
		${QS_WINDOWS_SRC}/activation_policy.cpp
	DEFINITIONS QS_WINDOWS_SRC="${QS_WINDOWS_SRC}"
	LIBRARIES Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 advapi32 dwmapi ole32
)

# The key-release gate behind `displays off`: settles only on the last release,
# cancels on new input, and ignores key repeat.
qs_windows_test(PORTABLE input_settle WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOWS_SRC}/input_settle.cpp
	LIBRARIES Qt6::Core Qt6::Test
)

# Explorer-hang guards: the bounded worker-stop contract keeps detached thread
# state on the heap, and the property-store policy skips shell-owned or
# unresponsive windows. No fixture window or live desktop is touched.
qs_windows_test(PORTABLE explorer_hang_hardening WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOWS_SRC}/services/systray/seed.cpp
	LIBRARIES Qt6::Core Qt6::Gui Qt6::Test user32 ole32
)

# Super-drag restore/placement waits: geometry decides completion, the deadline
# only reports failure.
qs_windows_test(PORTABLE super_drag_wait WIN32_DEFS WINDOWS_INCLUDE LIBRARIES Qt6::Core Qt6::Test)
add_library(super_drag_compile_check OBJECT ${QS_WINDOWS_SRC}/super_drag.cpp)
target_compile_definitions(super_drag_compile_check PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(super_drag_compile_check PRIVATE Qt6::Quick Qt6::Qml)

# Application id for a window whose process cannot be opened, such as the
# deferred User Account Control request of consent.exe. Reads the process
# snapshot only.
qs_windows_test(PORTABLE process_image_name WIN32_DEFS WINDOWS_INCLUDE LIBRARIES Qt6::Core Qt6::Test)

# WLAN interface routing: one explicit selection, privileged by connection
# state, kept while it stays enumerated, and every notification filtered by its
# GUID. Also the completed-refresh snapshot: the real Network state and networks
# model, with the WLAN and connectivity backends stubbed and never started.
qs_windows_test(PORTABLE network_wifi_route WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		network_wifi_stubs.cpp
		${QS_WINDOWS_SRC}/system/network.cpp
		${QS_WINDOWS_SRC}/system/network.hpp
		${QS_WINDOWS_SRC}/system/network_wifi.hpp
		${QS_WINDOWS_SRC}/system/network_connectivity.hpp
		${QS_WINDOWS_SRC}/system/network_wifi_item.cpp
		${QS_WINDOWS_SRC}/system/network_wifi_item.hpp
		${QS_WINDOWS_SRC}/../core/model.cpp
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Gui Qt6::Qml Qt6::Test
)

qs_windows_test(PORTABLE fullscreen_ownership WIN32_DEFS LIBRARIES Qt6::Core Qt6::Test user32)

qs_windows_test(PORTABLE display_transaction WIN32_DEFS
	SOURCES
		display_transaction_stubs.cpp
		${QS_WINDOWS_SRC}/system/displays.cpp
		${QS_WINDOWS_SRC}/system/displays.hpp
	DEFINITIONS QS_DISPLAYS_TEST
	LIBRARIES Qt6::Gui Qt6::Qml Qt6::Test user32
)

# The shared stub file provides InstanceInfo::CURRENT, BackgroundThreadPool and
# ServiceMessageWindow fakes for both clipboard fixtures in one object library.
add_library(qs_stub_clipboard OBJECT clipboard_capture_test_stubs.cpp)
target_compile_definitions(qs_stub_clipboard PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(qs_stub_clipboard PRIVATE Qt6::Gui Qt6::Qml Qt6::Test user32 gdi32)

foreach(suite IN ITEMS clipboard_capture clipboard_writer)
	qs_windows_test(PORTABLE ${suite} WIN32_DEFS
		SOURCES
			${QS_WINDOWS_SRC}/system/clipboard.cpp
			${QS_WINDOWS_SRC}/system/clipboard.hpp
			${QS_WINDOWS_SRC}/../core/redact.cpp
		LIBRARIES Qt6::Gui Qt6::Qml Qt6::Test user32 gdi32
	)
endforeach()
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/clipboard-fixture-data")

qs_windows_test(PORTABLE capture_dimensions WIN32_DEFS WINDOWS_INCLUDE
	LIBRARIES Qt6::Gui Qt6::Test windowsapp ole32
)

qs_windows_test(PORTABLE erm625_native_desktop_facade WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/virtual_desktops.cpp
		${QS_WINDOWS_SRC}/virtual_desktops.hpp
		${QS_WINDOWS_SRC}/native_desktop_accessor.cpp
		${QS_WINDOWS_SRC}/accessor_state.hpp
		${QS_WINDOWS_SRC}/services/message_window.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	DEFINITIONS QS_TEST
	LIBRARIES Qt6::Gui Qt6::Qml Qt6::Test ole32
)

qs_windows_test(PORTABLE network_wifi_identity WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		network_wifi_native_stubs.cpp
		network_wifi_stubs.cpp
		${QS_WINDOWS_SRC}/system/network.cpp
		${QS_WINDOWS_SRC}/system/network.hpp
		${QS_WINDOWS_SRC}/system/network_wifi.cpp
		${QS_WINDOWS_SRC}/system/network_wifi.hpp
		${QS_WINDOWS_SRC}/system/network_connectivity.hpp
		${QS_WINDOWS_SRC}/system/network_wifi_item.cpp
		${QS_WINDOWS_SRC}/system/network_wifi_item.hpp
		${QS_WINDOWS_SRC}/../core/model.cpp
	DEFINITIONS QS_TEST QS_WIFI_NATIVE_FIXTURE
	LIBRARIES Qt6::Gui Qt6::Qml Qt6::Test shell32
)

# The capture exclusion decision with fake Win32 calls. No window and no desktop.
qs_windows_test(PORTABLE capture_affinity WIN32_DEFS WINDOWS_INCLUDE
	LIBRARIES Qt6::Core Qt6::Test user32
)

set(QS_WINDOW_STACK_FIXTURE_SOURCES
	${QS_WINDOWS_SRC}/window_stack.cpp
	${QS_WINDOWS_SRC}/screen_identity.cpp
	${QS_WINDOWS_SRC}/../core/redact.cpp
	${QS_WINDOWS_SRC}/system_surface.cpp
	${QS_WINDOWS_SRC}/window_selectors.cpp
	${QS_WINDOWS_SRC}/activation_policy.cpp
	${QS_WINDOWS_SRC}/util.cpp
)

# The window stack snapshot's classification, frame mapping and QML conversion.
# It never enumerates a desktop.
qs_windows_test(PORTABLE window_stack WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOW_STACK_FIXTURE_SOURCES}
	LIBRARIES Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 advapi32 dwmapi ole32
)

# Capture exclusion and the window stack against real windows on a private
# desktop that is never switched to: affinity round trips for top-level, layered
# and child windows, and the enumeration order, restacking and exclusions.
qs_windows_test(EXECUTABLE capture_native WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_WINDOW_STACK_FIXTURE_SOURCES}
	LIBRARIES Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Test user32 gdi32 advapi32 dwmapi ole32
)

qs_windows_test(PORTABLE fileview_transaction
	SOURCES
		${QS_WINDOWS_SRC}/../io/fileview.cpp
		${QS_WINDOWS_SRC}/../io/fileview.hpp
	DEFINITIONS QS_FILEVIEW_TEST
	LIBRARIES Qt6::Qml Qt6::Test
)

qs_windows_test(PORTABLE elevated_helper WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/elevated_helper/native.cpp
		${QS_WINDOWS_SRC}/elevated_helper/protocol.cpp
	LIBRARIES Qt6::Core Qt6::Test user32 advapi32 dwmapi
)

qs_windows_test(EXECUTABLE elevated_helper_pipe WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/elevated_helper/client.hpp
		${QS_WINDOWS_SRC}/elevated_helper/native.cpp
		${QS_WINDOWS_SRC}/elevated_helper/protocol.cpp
	LIBRARIES Qt6::Core Qt6::Test user32 advapi32 dwmapi
)

# Metaobjects for the tiling fake-desktop boundary, shared by every suite in
# the portable_tiling domain runner instead of being generated per fixture.
add_library(qs_tiling_fakes OBJECT
	tiling_fake_desktop.hpp
	${QS_WINDOWS_SRC}/accessor_state.hpp
	${QS_WINDOWS_SRC}/hyprland/pin_support.hpp
)
target_compile_definitions(qs_tiling_fakes PRIVATE
	QS_TILING_FAKE_DESKTOP NOMINMAX WIN32_LEAN_AND_MEAN)
target_include_directories(qs_tiling_fakes PRIVATE ${QS_WINDOWS_SRC})
target_link_libraries(qs_tiling_fakes PRIVATE Qt6::Gui Qt6::GuiPrivate Qt6::Qml)

# Portable domain executables. Each registered fixture keeps its CTest name and
# tier label; the runner dispatches to the suite's renamed QTest entry point.
# Suites share an executable only when their seam stubs are compatible, so a
# fixture with a different body for the same production seam (for example
# startup::afterFirstFrame or windowsBuild) lives in a different runner.
qs_add_portable_runner(portable_core SUITES
	crash_relaunch_policy crash_retention redaction log_scrub log_redaction_guard
	supervisor_protocol
	transition_trace activation_policy fullscreen_app_state panel_topmost panel_focus_style
	dispatcher erm625_native_desktop_facade lazyloader object_model scriptmodel runtime_paths
)
qs_add_portable_runner(portable_runtime SUITES
	fs_utils ipc_limits input_settle super_drag_wait process_image_name window_action
	idle_request fullscreen_ownership capture_affinity explorer_hang_hardening desktop_embedding
	elevated_helper
)
qs_add_portable_runner(portable_tiling SUITES
	tiling_layout tiling_observability tiling_manager tiling_drag tiling_reload tiling_motion dispatcher_tiling window_decorations
	EXTRA_OBJECTS qs_tiling_fakes
)
qs_add_portable_runner(portable_services SUITES
	bt_pairing_policy mpris_status mpris_art_cache
	pw_audio_control pw_session_worker upower_status
)
qs_add_portable_runner(portable_display SUITES
	display_identity screen_identity panel_animation screenshot_jobs capture_dimensions
)
qs_add_portable_runner(portable_system SUITES
	brightness_route display_transaction power_profiles network_wifi_route
)
qs_add_portable_runner(portable_clipboard SUITES
	clipboard_capture clipboard_writer window_stack hyprland_monitor launcher_exit
	SKIP_REGISTER clipboard_capture clipboard_writer
	EXTRA_OBJECTS qs_stub_clipboard
)
add_test(NAME clipboard_capture COMMAND portable_clipboard --suite clipboard_capture
	-o "${CMAKE_CURRENT_BINARY_DIR}/clipboard-qt.xml,xml" -o -,txt
)
add_test(NAME clipboard_writer COMMAND portable_clipboard --suite clipboard_writer
	-o "${CMAKE_CURRENT_BINARY_DIR}/clipboard-writer-qt.xml,xml" -o -,txt
)
set_tests_properties(clipboard_capture clipboard_writer PROPERTIES
	RESOURCE_LOCK clipboard-fixture-data)

qs_add_portable_runner(portable_launch_request SUITES launch_request)
qs_add_portable_runner(portable_app_actions SUITES app_actions)
qs_add_portable_runner(portable_qmlcache SUITES qmlcache)
add_test(NAME qmlcache_bundle COMMAND Python3::Interpreter -B "${QS_TOOLS}/test_qmlcache_bundle.py")
qs_add_portable_runner(portable_dispatch_refusal SUITES dispatch_refusal)
qs_add_portable_runner(portable_hyprland_qml SUITES hyprland_qml)
qs_add_portable_runner(portable_hooks SUITES
	hotkeys_routing process_launch wallpaper_target fileview_transaction
)
# The taskbar-filter variant runs only the suite slots that read
# QS_WINDOWS_TASKBAR_SHORTCUT_FILTER; the remaining slots assert the same under
# either value, so rerunning them adds no coverage.
add_test(NAME hotkeys_routing_taskbar_filter COMMAND portable_hooks
	--suite hotkeys_routing taskbarSwitchControlsRegistrationAndEmptyMapOwnership
)
qs_add_portable_runner(portable_input SUITES
	keyboard_hook foreground_observer virtual_desktops
)
add_test(NAME keyboard_hook_taskbar_filter COMMAND portable_input
	--suite keyboard_hook
	taskbarSwitchRoutesThroughTheExistingHook
	taskbarHookBindHasPriority
	taskbarFiltersNativeWinWithoutRoutingShellBinds
	taskbarMaskedReleasePreservesMetadataAndFailureFallback
	taskbarPolicyExactDecisionTable
	taskbarRepeatsAndKeyUpRemainOwnedAfterModifiersChange
	taskbarWaitsForLastWinAndIgnoresOwnInjections
	taskbarNewSequenceAndResetClearPendingMask
	taskbarBindsWinWithoutClaimingTheirRelease
)
qs_add_portable_runner(portable_input_timing SUITES input_timing)
qs_add_portable_runner(portable_input_settings SUITES input_settings)
add_test(NAME input_mask COMMAND portable_input_settings --suite input_settings
	hookTracksSwallowedButtons hookRecoversFromMissingButtonUp
)
qs_add_portable_runner(portable_network SUITES
	network_wifi_identity native_desktop_recovery
)

set_tests_properties(hotkeys_routing_taskbar_filter keyboard_hook_taskbar_filter PROPERTIES
	ENVIRONMENT "QT_QPA_PLATFORM=offscreen;QS_WINDOWS_TASKBAR_SHORTCUT_FILTER=1")
set_tests_properties(screen_identity hyprland_monitor panel_animation screenshot_jobs
	lazyloader foreground_observer display_identity window_stack dispatcher_tiling
	erm625_native_desktop_facade capture_dimensions fileview_transaction input_timing
	PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
set_tests_properties(clipboard_capture clipboard_writer PROPERTIES ENVIRONMENT
	"QS_CLIPBOARD_FIXTURE_ROOT=${CMAKE_CURRENT_BINARY_DIR}/clipboard-fixture-data;QT_QPA_PLATFORM=offscreen"
)

set(QS_PERF_WINDOW_FIXTURE_SOURCES
		panel_hidden_reembed_test_stubs.cpp
		${QS_WINDOWS_SRC}/panel_window.cpp
		${QS_WINDOWS_SRC}/panel_window.hpp
		${QS_WINDOWS_SRC}/appbar.cpp
		${QS_WINDOWS_SRC}/supervisor_bridge.cpp
		${QS_WINDOWS_SRC}/appbar.hpp
		${QS_WINDOWS_SRC}/blur.cpp
		${QS_WINDOWS_SRC}/blur.hpp
		${QS_WINDOWS_SRC}/blur_shapes.cpp
		${QS_WINDOWS_SRC}/input_mask.cpp
		${QS_WINDOWS_SRC}/input_mask.hpp
		${QS_WINDOWS_SRC}/panel_animation.cpp
		${QS_WINDOWS_SRC}/panel_animation.hpp
		${QS_WINDOWS_SRC}/panel_effects.cpp
		${QS_WINDOWS_SRC}/panel_effects.hpp
		${QS_WINDOWS_SRC}/panel_pin_state.hpp
		${QS_WINDOWS_SRC}/panel_topmost.hpp
		${QS_WINDOWS_SRC}/layer_rules.cpp
		${QS_WINDOWS_SRC}/fullscreen_occluders.cpp
		${QS_WINDOWS_SRC}/screen_identity.cpp
		${QS_WINDOWS_SRC}/screen_identity.hpp
		${QS_WINDOWS_SRC}/startup.cpp
		${QS_WINDOWS_SRC}/system_surface.cpp
		${QS_WINDOWS_SRC}/system_surface.hpp
		${QS_WINDOWS_SRC}/transition_trace.cpp
		${QS_WINDOWS_SRC}/virtual_desktops.cpp
		${QS_WINDOWS_SRC}/virtual_desktops.hpp
		${QS_WINDOWS_SRC}/window_tracker.cpp
		${QS_WINDOWS_SRC}/window_action_refusal.cpp
		${QS_WINDOWS_SRC}/window_tracker.hpp
		${QS_WINDOWS_SRC}/window_selectors.cpp
		${QS_WINDOWS_SRC}/window_selectors.hpp
		${QS_WINDOWS_SRC}/native_desktop_accessor.cpp
		${QS_WINDOWS_SRC}/native_desktop_accessor.hpp
		${QS_WINDOWS_SRC}/accessor_state.hpp
		${QS_WINDOWS_SRC}/services/message_window.cpp
		${QS_WINDOWS_SRC}/services/message_window.hpp
		${QS_WINDOWS_SRC}/desktop_host.cpp
		${QS_WINDOWS_SRC}/desktop_host.hpp
		${QS_WINDOWS_SRC}/activation_policy.cpp
		${QS_WINDOWS_SRC}/util.cpp
		${QS_WINDOWS_SRC}/../core/reload.hpp
		${QS_WINDOWS_SRC}/../core/qmlscreen.cpp
		${QS_WINDOWS_SRC}/../core/qmlscreen.hpp
		${QS_WINDOWS_SRC}/../core/region.cpp
		${QS_WINDOWS_SRC}/../core/types.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
		${QS_WINDOWS_SRC}/../window/proxywindow.cpp
		${QS_WINDOWS_SRC}/../window/proxywindow.hpp
		${QS_WINDOWS_SRC}/../window/windowinterface.cpp
		${QS_WINDOWS_SRC}/../window/windowinterface.hpp
		${QS_WINDOWS_SRC}/../window/panelinterface.cpp
		${QS_WINDOWS_SRC}/../window/panelinterface.hpp
)
set(QS_PERF_WINDOW_FIXTURE_INCLUDES ${QS_WINDOWS_SRC}/.. ${QS_WINDOWS_SRC}/../core ${QS_WINDOWS_SRC}/../window)
set(QS_PERF_WINDOW_FIXTURE_LIBRARIES
		Qt6::Gui Qt6::GuiPrivate Qt6::Qml Qt6::Quick Qt6::QuickPrivate Qt6::Test user32 advapi32 dwmapi
		ole32 oleaut32 shell32 shlwapi gdi32 windowsapp runtimeobject CoreMessaging
)

qs_windows_test(EXECUTABLE input_region WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_PERF_WINDOW_FIXTURE_SOURCES}
	DEFINITIONS QS_TEST
	INCLUDES ${QS_PERF_WINDOW_FIXTURE_INCLUDES}
	LIBRARIES ${QS_PERF_WINDOW_FIXTURE_LIBRARIES}
	ENVIRONMENT QT_QPA_PLATFORM=windows QT_QUICK_BACKEND=software QSG_RENDER_LOOP=basic
)

qs_windows_test(EXECUTABLE appbar_exclusion WIN32_DEFS WINDOWS_INCLUDE
	SOURCES ${QS_PERF_WINDOW_FIXTURE_SOURCES} ${QS_WINDOWS_SRC}/appbar_exclusion.cpp ${QS_WINDOWS_SRC}/appbar_exclusion.hpp
	DEFINITIONS QS_TEST
	INCLUDES ${QS_PERF_WINDOW_FIXTURE_INCLUDES}
	LIBRARIES ${QS_PERF_WINDOW_FIXTURE_LIBRARIES}
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)

qs_windows_test(EXECUTABLE screencopy_hidden_release WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_PERF_WINDOW_FIXTURE_SOURCES}
		${QS_WINDOWS_SRC}/capture.cpp
		${QS_WINDOWS_SRC}/capture.hpp
		${QS_WINDOWS_SRC}/capture_color.cpp
		${QS_WINDOWS_SRC}/capture_device.cpp
		${QS_WINDOWS_SRC}/capture_format.cpp
		${QS_WINDOWS_SRC}/capture_texture.cpp
		${QS_WINDOWS_SRC}/wayland/screencopy_view.cpp
		${QS_WINDOWS_SRC}/wayland/screencopy_view.hpp
		${QS_WINDOWS_SRC}/wayland/toplevel.cpp
		${QS_WINDOWS_SRC}/wayland/toplevel.hpp
		${QS_WINDOWS_SRC}/../core/model.cpp
	DEFINITIONS QS_TEST
	INCLUDES ${QS_PERF_WINDOW_FIXTURE_INCLUDES} ${CMAKE_CURRENT_BINARY_DIR}/screencopy_moc
	LIBRARIES ${QS_PERF_WINDOW_FIXTURE_LIBRARIES} d3d11 dxgi mfplat mf mfuuid
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/screencopy_moc)
qt_generate_moc(${QS_WINDOWS_SRC}/capture.cpp
	${CMAKE_CURRENT_BINARY_DIR}/screencopy_moc/capture.moc TARGET screencopy_hidden_release_test)
qt_generate_moc(${QS_WINDOWS_SRC}/capture.hpp
	${CMAKE_CURRENT_BINARY_DIR}/screencopy_moc/moc_capture.cpp TARGET screencopy_hidden_release_test)
target_sources(screencopy_hidden_release_test PRIVATE
	${CMAKE_CURRENT_BINARY_DIR}/screencopy_moc/capture.moc
	${CMAKE_CURRENT_BINARY_DIR}/screencopy_moc/moc_capture.cpp
)

qs_windows_test(EXECUTABLE capture_idle_release WIN32_DEFS WINDOWS_INCLUDE
	SOURCES
		${QS_WINDOWS_SRC}/capture_device.cpp
		${QS_WINDOWS_SRC}/capture_format.cpp
		${QS_WINDOWS_SRC}/capture_texture.cpp
		${QS_WINDOWS_SRC}/capture_color.cpp
		${QS_WINDOWS_SRC}/../core/redact.cpp
	DEFINITIONS QS_TEST
	INCLUDES ${QS_WINDOWS_SRC} ${CMAKE_CURRENT_BINARY_DIR}/capture_idle_moc
	LIBRARIES Qt6::Gui Qt6::Qml Qt6::Quick Qt6::Test d3d11 windowsapp ole32 dxgi user32 runtimeobject
	ENVIRONMENT QT_QPA_PLATFORM=offscreen
)
file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/capture_idle_moc)
set_target_properties(capture_idle_release_test PROPERTIES AUTOMOC OFF)
qt_generate_moc(capture_idle_release_test.cpp
	${CMAKE_CURRENT_BINARY_DIR}/capture_idle_moc/capture_idle_release_test.moc TARGET capture_idle_release_test)
qt_generate_moc(${QS_WINDOWS_SRC}/capture.cpp
	${CMAKE_CURRENT_BINARY_DIR}/capture_idle_moc/capture.moc TARGET capture_idle_release_test)
qt_generate_moc(${QS_WINDOWS_SRC}/capture.hpp
	${CMAKE_CURRENT_BINARY_DIR}/capture_idle_moc/moc_capture.cpp TARGET capture_idle_release_test)
target_sources(capture_idle_release_test PRIVATE
	${CMAKE_CURRENT_BINARY_DIR}/capture_idle_moc/capture_idle_release_test.moc
	${CMAKE_CURRENT_BINARY_DIR}/capture_idle_moc/capture.moc
	${CMAKE_CURRENT_BINARY_DIR}/capture_idle_moc/moc_capture.cpp
)

# Runtime tiers. Every registered fixture belongs to exactly one tier, and
# configuration fails on an unclassified or doubly classified fixture.
#   portable: fakes and offscreen Qt only; required in hosted CI.
#   native:   hidden or message-only windows, helper processes or a private
#             desktop; no visible input-desktop windows.
#   desktop:  visible native windows on the input desktop; run by hand with
#             the shell stopped.
#   gpu:      real D3D11 devices or RHI rendering.
#   machine:  reads installed-app metadata from this machine.
set(QS_TESTS_PORTABLE
	render_probe
	wallpaper_target screen_identity hyprland_monitor panel_animation
	screenshot_jobs fs_utils ipc_limits redaction log_scrub log_redaction_guard
	supervisor_protocol
	crash_relaunch_policy crash_retention desktopentry_monitor
	tiling_layout dispatcher virtual_desktops hotkeys_routing hotkeys_routing_taskbar_filter
	keyboard_hook keyboard_hook_taskbar_filter input_timing input_settings input_mask
	bt_pairing_policy mpris_status mpris_art_cache pw_audio_control
	upower_status tiling_observability tiling_manager tiling_drag tiling_reload tiling_motion window_decorations
	transition_trace foreground_observer activation_policy fullscreen_app_state
	panel_topmost panel_focus_style power_profiles brightness_route display_identity
	window_action
	native_desktop_recovery pw_session_worker idle_request launcher_exit input_settle
	super_drag_wait process_image_name explorer_hang_hardening process_launch launch_request
	network_wifi_route runtime_paths lazyloader object_model scriptmodel app_actions dispatch_refusal dispatcher_tiling hyprland_qml
	fullscreen_ownership display_transaction clipboard_capture clipboard_writer capture_dimensions
	erm625_native_desktop_facade network_wifi_identity capture_affinity window_stack
	fileview_transaction desktop_embedding elevated_helper
	qmlcache qmlcache_bundle
)
set(QS_TESTS_NATIVE
	appbar_call appbar_exclusion tray_hook tray_host tray_notify keyboard_layout native_lifetime
	notification_mirror_consent desktop_underlay capture_native daemon_handshake elevated_helper_pipe input_region
	desktopentry_launch
)
# Additional hosted selection, not a replacement runtime tier. These fixtures
# supply their own windows/services and need neither Explorer nor D3D hardware.
# capture_native requires DWM composition for display-affinity round trips.
set(QS_TESTS_HOSTED_NATIVE
	appbar_call appbar_exclusion tray_hook tray_host tray_notify keyboard_layout native_lifetime
	notification_mirror_consent desktop_underlay daemon_handshake input_region
)
set(QS_TESTS_DESKTOP system_surface desktop_zorder panel_hidden_reembed)
set(QS_TESTS_GPU capture_format capture_device capture_color video_node capture_idle_release screencopy_hidden_release)
set(QS_TESTS_MACHINE mpris_app_identity)

get_property(QS_REGISTERED_TESTS DIRECTORY PROPERTY TESTS)
foreach(test IN LISTS QS_REGISTERED_TESTS)
	set(tiers "")
	foreach(tier PORTABLE NATIVE DESKTOP GPU MACHINE)
		if(test IN_LIST QS_TESTS_${tier})
			string(TOLOWER ${tier} label)
			list(APPEND tiers ${label})
		endif()
	endforeach()
	list(LENGTH tiers count)
	if(NOT count EQUAL 1)
		message(FATAL_ERROR "Fixture '${test}' needs exactly one runtime tier, has: '${tiers}'")
	endif()
	set_tests_properties(${test} PROPERTIES LABELS ${tiers} TIMEOUT 120)
	if(test IN_LIST QS_TESTS_HOSTED_NATIVE)
		set_property(TEST ${test} APPEND PROPERTY LABELS hosted-native)
	endif()
	# Without a console Qt Test sends its log to OutputDebugString, so CTest
	# would capture no assertion or skip text.
	set_property(TEST ${test} APPEND PROPERTY ENVIRONMENT QT_FORCE_STDERR_LOGGING=1)
endforeach()
foreach(test IN LISTS QS_TESTS_HOSTED_NATIVE)
	if(NOT test IN_LIST QS_TESTS_NATIVE)
		message(FATAL_ERROR "Hosted fixture '${test}' must belong to the native tier")
	endif()
endforeach()
foreach(tier PORTABLE NATIVE DESKTOP GPU MACHINE)
	foreach(test IN LISTS QS_TESTS_${tier})
		if(NOT test IN_LIST QS_REGISTERED_TESTS)
			message(FATAL_ERROR "Tier list names unregistered fixture '${test}'")
		endif()
	endforeach()
endforeach()
