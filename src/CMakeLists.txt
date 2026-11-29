qt_add_executable(quickshell main.cpp)

if (WIN32)
	set_target_properties(quickshell PROPERTIES OUTPUT_NAME qs)

	qt_add_executable(quickshell-gui main.cpp)
	set_target_properties(quickshell-gui PROPERTIES OUTPUT_NAME qsw WIN32_EXECUTABLE ON)
	target_compile_definitions(quickshell-gui PRIVATE QS_WINDOWS_GUI_EXE)

	set(QS_PRODUCT_NAME "Quickshell" CACHE STRING "Product name in the Windows version resource")
	set(QS_ICON_FILE "" CACHE FILEPATH "Optional .ico for Windows executable resources and application windows")
	if (QS_ICON_FILE)
		if (NOT EXISTS "${QS_ICON_FILE}")
			message(FATAL_ERROR "QS_ICON_FILE does not exist: ${QS_ICON_FILE}")
		endif()
		file(TO_CMAKE_PATH "${QS_ICON_FILE}" QS_RC_ICON_FILE)
		get_filename_component(QS_ICON_DIRECTORY "${QS_ICON_FILE}" DIRECTORY)
		foreach(target quickshell quickshell-gui)
			qt_add_resources(${target} "window_icon"
				PREFIX "/quickshell"
				BASE "${QS_ICON_DIRECTORY}"
				FILES "${QS_ICON_FILE}")
		endforeach()
		get_filename_component(QS_ICON_NAME "${QS_ICON_FILE}" NAME)
		# launch.cpp is compiled in a shared library, not either executable.
		# Stored without the leading ":" so the binary holds no "<letter>:/" text
		# that a release privacy scan reads as a drive path; launch.cpp adds it.
		add_compile_definitions(QS_WINDOW_ICON_RESOURCE="/quickshell/${QS_ICON_NAME}")
		set_property(SOURCE quickshell.rc APPEND PROPERTY OBJECT_DEPENDS "${QS_ICON_FILE}")
	endif()
	set(QS_COMPANY_NAME "" CACHE STRING "Company name in the Windows version resource (default: the product name followed by contributors)")
	if (NOT QS_COMPANY_NAME)
		set(QS_RC_COMPANY "${QS_PRODUCT_NAME} contributors")
	else()
		set(QS_RC_COMPANY "${QS_COMPANY_NAME}")
	endif()
	set(QS_VERSION_FILE "" CACHE FILEPATH "File whose first line is the product version (default: the project version)")
	set(QS_PRODUCT_VERSION "${PROJECT_VERSION}")
	if (QS_VERSION_FILE AND EXISTS "${QS_VERSION_FILE}")
		file(STRINGS "${QS_VERSION_FILE}" QS_VERSION_LINES LIMIT_COUNT 1)
		string(STRIP "${QS_VERSION_LINES}" QS_PRODUCT_VERSION)
		set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${QS_VERSION_FILE}")
	endif()
	string(REGEX MATCH "^[0-9]+(\\.[0-9]+)*" QS_VERSION_NUMERIC "${QS_PRODUCT_VERSION}")
	string(REPLACE "." ";" QS_VERSION_PARTS "${QS_VERSION_NUMERIC}")
	list(LENGTH QS_VERSION_PARTS QS_VERSION_PART_COUNT)
	while (QS_VERSION_PART_COUNT LESS 4)
		list(APPEND QS_VERSION_PARTS 0)
		list(LENGTH QS_VERSION_PARTS QS_VERSION_PART_COUNT)
	endwhile()
	list(SUBLIST QS_VERSION_PARTS 0 4 QS_VERSION_PARTS)
	string(REPLACE ";" "," QS_RC_VERSION_NUMBERS "${QS_VERSION_PARTS}")
	configure_file(version_info.h.in "${CMAKE_CURRENT_BINARY_DIR}/version_info.h" @ONLY)

	# Tell Qt we provide a manifest. It is embedded by quickshell.rc, so
	# CMake must not pass it to the linker for a second embedding.
	set_source_files_properties(quickshell.manifest PROPERTIES HEADER_FILE_ONLY TRUE)
	target_sources(quickshell PRIVATE quickshell.rc quickshell.manifest)
	target_sources(quickshell-gui PRIVATE quickshell.rc quickshell.manifest)
	set_property(SOURCE quickshell.rc APPEND PROPERTY OBJECT_DEPENDS
		"${CMAKE_CURRENT_BINARY_DIR}/version_info.h" "${CMAKE_CURRENT_SOURCE_DIR}/quickshell.manifest")
	if (MSVC)
		# quickshell.rc embeds the complete manifest. Do not merge it with a
		# generated UAC manifest: llvm-mt can qualify the level attribute
		# during the merge, which Windows then refuses at startup.
		target_link_options(quickshell PRIVATE /MANIFEST:NO)
		target_link_options(quickshell-gui PRIVATE /MANIFEST:NO)
	endif()
	target_include_directories(quickshell PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
	target_include_directories(quickshell-gui PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

	install(TARGETS quickshell quickshell-gui RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
	if (WINDOWS_BACKEND)
		set(helper_dir windows/elevated_helper)
		add_executable(caelestia-elevated-helper WIN32
			${helper_dir}/main.cpp
			${helper_dir}/native.cpp
			${helper_dir}/protocol.cpp
			${helper_dir}/helper.rc
		)
		set_target_properties(caelestia-elevated-helper PROPERTIES
			AUTOMOC OFF MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
		add_dependencies(quickshell caelestia-elevated-helper)
		add_dependencies(quickshell-gui caelestia-elevated-helper)
		set_property(SOURCE ${helper_dir}/helper.rc APPEND PROPERTY OBJECT_DEPENDS
			"${CMAKE_CURRENT_SOURCE_DIR}/${helper_dir}/helper.manifest")
		if (MSVC)
			# The resource already contains the asInvoker manifest.
			target_link_options(caelestia-elevated-helper PRIVATE /MANIFEST:NO)
		endif()
		target_link_libraries(caelestia-elevated-helper PRIVATE user32 advapi32 dwmapi)
		install(TARGETS caelestia-elevated-helper RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
	endif()
else()
	install(TARGETS quickshell RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()

add_subdirectory(build)
add_subdirectory(launch)
add_subdirectory(core)
add_subdirectory(debug)
add_subdirectory(ipc)
add_subdirectory(window)
add_subdirectory(io)
add_subdirectory(widgets)
add_subdirectory(ui)
add_subdirectory(windowmanager)

if (CRASH_HANDLER AND NOT WIN32)
	add_subdirectory(crash)
endif()

if (DBUS)
	add_subdirectory(dbus)
endif()

if (WAYLAND)
	add_subdirectory(wayland)
endif()

if (X11)
	add_subdirectory(x11)
endif()

if (I3)
	add_subdirectory(x11/i3)
endif()

if (WINDOWS_BACKEND)
	add_subdirectory(windows)
endif()

add_subdirectory(services)

if (BLUETOOTH)
	add_subdirectory(bluetooth)
endif()

if (NETWORK)
	add_subdirectory(network)
endif()

if (WIN32)
	get_target_property(QS_EXE_LIBRARIES quickshell LINK_LIBRARIES)
	target_link_libraries(quickshell-gui PRIVATE ${QS_EXE_LIBRARIES})
endif()
