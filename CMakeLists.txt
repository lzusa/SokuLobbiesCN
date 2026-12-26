cmake_minimum_required(VERSION 3.15)
project(SokuLobbies)

# Some build presets replace CMAKE_CXX_FLAGS, dropping MSVC's default /EHsc.
# JSON error handling and worker cleanup require real C++ exception unwinding.
if(MSVC)
	add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/EHsc>)
endif()

SET(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -pthread")
set(MAIN_SERVER_HOST "pinkysmile.fr")
set(NOLOG 1)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_MODULE_PATH ${PROJECT_SOURCE_DIR}/pkgs)
option(SOKU_SPECTATOR_TEST_CLIENT "Allow the dedicated test client to authenticate against the test hostlist" OFF)
option(SOKULOBBIES_BUILD_SPECTATOR_CORE "Build the Linux spectator UDP core" OFF)
if(SOKULOBBIES_BUILD_SPECTATOR_CORE)
	add_subdirectory(src/SpectatorCore)
endif()

if (CMAKE_BUILD_TYPE STREQUAL Debug)
	if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
		add_compile_options(-W -Wall -Wextra)
	endif ()
	add_compile_definitions(_DEBUG=1)
else ()
	add_compile_definitions(NDEBUG=1)
endif ()
if (NOLOG)
	add_compile_definitions(_LOBBYNOLOG=1)
endif()
if (ASAN)
	if (WIN32)
		if (NOT CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
			add_compile_options(/fsanitize=address)
			add_link_options(/fsanitize=address)
		endif()
	else ()
		add_compile_options(-fsanitize=address)
		add_link_options(-fsanitize=address)
	endif ()
endif ()

include_directories(src/Common)
find_package(SFML)

add_executable(
	SokuLobbiesMainServer
	src/Common/Socket.hpp
	src/Common/Socket.cpp
	src/MainServer/main.cpp
	src/Common/GuardedMutex.cpp
	src/Common/GuardedMutex.hpp
	src/Common/Utils.cpp
	src/Common/Utils.hpp
)
if (WIN32)
	target_link_libraries(SokuLobbiesMainServer ws2_32)
endif()

if (SFML_FOUND)

	add_executable(
		SokuLobbiesServer
		src/Server/main.cpp
		src/Common/Packet.hpp
		src/Common/Packet.cpp
		src/Common/Socket.hpp
		src/Common/Socket.cpp
		src/Server/Connection.cpp
		src/Server/Connection.hpp
		src/Server/MessageAdmission.hpp
		src/Server/OutboundQueue.hpp
		src/Server/FanoutBudget.hpp
		src/Server/AsyncLog.cpp
		src/Server/AsyncLog.hpp
		src/Server/StateExecutor.hpp
		src/Server/NetworkReactor.cpp
		src/Server/HotUpdate.cpp
		src/Server/NetworkReactor.hpp
		src/Server/Server.cpp
		src/Server/Server.hpp
		src/Common/GuardedMutex.cpp
		src/Common/GuardedMutex.hpp
		src/Common/Utils.cpp
		src/Common/Utils.hpp
		src/Common/encodingConverter.cpp
		src/Common/encodingConverter.hpp
		src/Common/shiftJISConvTable.inl
		src/Common/shiftJISReverseConvTable.inl
	)
	if (MAIN_SERVER_HOST)
		target_compile_definitions(SokuLobbiesServer PRIVATE MAIN_SERVER_HOST="${MAIN_SERVER_HOST}")
	endif ()
	if (MSVC)
		set_property(TARGET SokuLobbiesServer PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
		target_compile_options(SokuLobbiesServer PRIVATE /utf-8 /DNOMINMAX)
		target_link_options(SokuLobbiesServer PRIVATE "$<$<CONFIG:Release>:/PDBALTPATH:SokuLobbiesServer.pdb>")
	endif()
	target_include_directories(SokuLobbiesServer PRIVATE ${SFML_INCLUDE_DIRS} src/SokuMod)
	if (WIN32)
		target_link_libraries(SokuLobbiesServer ${SFML_NETWORK_LIBRARY} ${SFML_SYSTEM_LIBRARY} ws2_32)
	else()
		target_link_libraries(SokuLobbiesServer ${SFML_NETWORK_LIBRARY} ${SFML_SYSTEM_LIBRARY})
	endif()
	option(SOKULOBBIES_BUILD_SERVER_TESTS "Build server connection, traffic and auto-kick regression tests" OFF)
	if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
		target_compile_definitions(SokuLobbiesServer PRIVATE SOKU_EPOLL_NETWORK=1)
	endif()
	if (SOKULOBBIES_BUILD_SERVER_TESTS)
		enable_testing()
		get_target_property(SERVER_TEST_SOURCES SokuLobbiesServer SOURCES)
		list(REMOVE_ITEM SERVER_TEST_SOURCES src/Server/main.cpp)
		add_executable(SokuLobbiesServerTests tests/ServerStateTests.cpp ${SERVER_TEST_SOURCES})
		if (MSVC)
			target_compile_options(SokuLobbiesServerTests PRIVATE /utf-8 /DNOMINMAX)
		endif()
		target_compile_definitions(SokuLobbiesServerTests PRIVATE MAIN_SERVER_HOST="${MAIN_SERVER_HOST}")
		if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
			target_compile_definitions(SokuLobbiesServerTests PRIVATE SOKU_EPOLL_NETWORK=1)
		endif()
		target_include_directories(SokuLobbiesServerTests PRIVATE ${SFML_INCLUDE_DIRS} src/SokuMod src/Server)
		target_link_libraries(SokuLobbiesServerTests ${SFML_NETWORK_LIBRARY} ${SFML_SYSTEM_LIBRARY})
		if (WIN32)
			target_link_libraries(SokuLobbiesServerTests ws2_32)
		endif()
		add_test(NAME ServerStateRegression COMMAND SokuLobbiesServerTests)
		set_tests_properties(ServerStateRegression PROPERTIES TIMEOUT 60)
		if (UNIX)
			find_package(Python3 COMPONENTS Interpreter QUIET)
			if (Python3_Interpreter_FOUND)
				add_test(NAME ServerLogPipeBackpressure COMMAND ${Python3_EXECUTABLE}
					${CMAKE_SOURCE_DIR}/tests/test_server_log_pipe.py $<TARGET_FILE:SokuLobbiesServerTests>)
				set_tests_properties(ServerLogPipeBackpressure PROPERTIES TIMEOUT 20)
			endif()
		endif()
	endif()
endif()

option(SOKULOBBIES_BUILD_CLIENT_TESTS "Build standalone client transport regression tests" OFF)
if (SOKULOBBIES_BUILD_CLIENT_TESTS)
	enable_testing()
	add_executable(SokuLobbiesClientTests tests/ClientTransportTests.cpp src/Common/Packet.cpp src/Common/Socket.cpp src/SokuMod/ClientChatLog.cpp)
	target_include_directories(SokuLobbiesClientTests PRIVATE src/SokuMod)
	if (WIN32)
		target_link_libraries(SokuLobbiesClientTests ws2_32)
		add_executable(SokuLobbiesPerformanceTests tests/ClientPerformanceTests.cpp src/SokuMod/ClientPerformance.cpp src/SokuMod/ClientRenderDiagnostics.cpp)
		target_include_directories(SokuLobbiesPerformanceTests PRIVATE src/SokuMod)
		target_compile_definitions(SokuLobbiesPerformanceTests PRIVATE SOKU_CLIENT_PERFORMANCE=1 SOKU_PERFORMANCE_TESTS=1 _CRT_SECURE_NO_WARNINGS)
		target_link_libraries(SokuLobbiesPerformanceTests psapi user32)
		add_test(NAME ClientPerformanceRegression COMMAND SokuLobbiesPerformanceTests)
		set_tests_properties(ClientPerformanceRegression PROPERTIES TIMEOUT 20)
	endif()
	if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
		target_link_libraries(SokuLobbiesClientTests stdc++fs)
	endif()
	add_test(NAME ClientTransportRegression COMMAND SokuLobbiesClientTests)
	set_tests_properties(ClientTransportRegression PROPERTIES TIMEOUT 20)
	add_executable(SokuLobbiesStatsTests tests/CharacterGameStatsTests.cpp)
	target_include_directories(SokuLobbiesStatsTests PRIVATE src/SokuMod)
	add_test(NAME CharacterGameStatsRegression COMMAND SokuLobbiesStatsTests)
	set_tests_properties(CharacterGameStatsRegression PROPERTIES TIMEOUT 20)
endif()

if ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "MSVC")
	add_definitions(-DWINVER=0x0600 -D_WIN32_WINNT=0x0600)
	if (CMAKE_BUILD_TYPE STREQUAL Debug)
		set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDebug")
	else()
		set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded")
	endif()
	add_subdirectory(src/SokuMod/SokuLib)
	add_library(SokuSpectatorSocksMod MODULE src/SpectatorSocksMod/main.cpp)
	target_include_directories(SokuSpectatorSocksMod PRIVATE src/SokuMod/SokuLib/src)
	target_link_libraries(SokuSpectatorSocksMod PRIVATE SokuLib shell32 user32)

	# mbedTLS
	option(ENABLE_PROGRAMS "" OFF)
	option(INSTALL_MBEDTLS_HEADERS "" OFF)
	option(MBEDTLS_FATAL_WARNINGS "" OFF)
	add_subdirectory(src/SokuMod/mbedtls EXCLUDE_FROM_ALL)

	add_library(mbedtls_shim INTERFACE)
	target_link_libraries(mbedtls_shim INTERFACE mbedtls mbedx509 mbedcrypto)

	# workaround for curl: link against our local mbedtls rather than search for it
	function(find_package)
		if(ARGV0 STREQUAL "MbedTLS")
			set(MBEDTLS_INCLUDE_DIRS "${CMAKE_SOURCE_DIR}/src/SokuMod/mbedtls/include" CACHE STRING "")
			set(MBEDTLS_LIBRARIES "" CACHE STRING "")
			mark_as_advanced(MBEDTLS_INCLUDE_DIRS MBEDTLS_LIBRARIES)
		else()
			_find_package(${ARGV})
		endif()
	endfunction()

	# workaround for curl: don't try installing any export files
	function(install)
		if(ARGV0 STREQUAL "EXPORT")
		else()
			_install(${ARGV})
		endif()
	endfunction()


	# cURL
	option(BUILD_CURL_EXE           "" OFF)
	option(BUILD_SHARED_LIBS        "" OFF)
	option(BUILD_TESTING            "" OFF)
	option(CURL_STATIC_CRT          "" ON)
	option(HTTP_ONLY                "" ON)
	option(CURL_DISABLE_CRYPTO_AUTH "" ON)
	option(ENABLE_MANUAL            "" OFF)
	option(CURL_USE_OPENSSL         "" OFF)
	option(CURL_USE_MBEDTLS         "" ON)
	option(CURL_DISABLE_LDAP        "" ON)
	option(CURL_ZLIB                "" OFF)
	option(CMAKE_USE_LIBSSH2        "" OFF)
	option(ENABLE_UNIX_SOCKETS      "" OFF)
	option(CURL_CA_BUNDLE           "" none)
	option(CURL_CA_PATH             "" none)
	option(CURL_WINDOWS_SSPI        "" OFF)
	add_subdirectory(src/SokuMod/curl EXCLUDE_FROM_ALL)

	set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /Brepro")
	set(CMAKE_MODULE_LINKER_FLAGS "${CMAKE_MODULE_LINKER_FLAGS} /Brepro")
	set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} /Brepro")

	add_library(
		"SokuLobbiesMod"
		MODULE
		src/SokuMod/version.rc
		src/SokuMod/main.cpp
		src/Common/Packet.hpp
		src/Common/Packet.cpp
		src/Common/Socket.hpp
		src/Common/Socket.cpp
		src/SokuMod/LobbyMenu.cpp
		src/SokuMod/LobbyMenu.hpp
		src/SokuMod/Connection.cpp
		src/SokuMod/Connection.hpp
		src/SokuMod/Blocklist.cpp
		src/SokuMod/Blocklist.hpp
		src/SokuMod/InputBox.cpp
		src/SokuMod/InputBox.cpp
		src/SokuMod/IniConfig.cpp
		src/SokuMod/IniConfig.hpp
		src/SokuMod/InLobbyMenu.cpp
		src/SokuMod/ClientChatLog.cpp
		src/SokuMod/ClientChatLog.hpp
		src/SokuMod/ClientTransport.hpp
		src/SokuMod/CharacterGameStats.hpp
		src/SokuMod/InLobbyMenu.cpp
		src/SokuMod/getPublicIp.hpp
		src/SokuMod/getPublicIp.cpp
		src/SokuMod/Player.cpp
		src/SokuMod/Player.hpp
		src/Common/GuardedMutex.cpp
		src/Common/GuardedMutex.hpp
		src/Common/Utils.cpp
		src/Common/Utils.hpp
		src/SokuMod/data.hpp
		src/SokuMod/AchievementsMenu.cpp
		src/SokuMod/AchievementsMenu.hpp
		src/SokuMod/StatsMenu.cpp
		src/SokuMod/StatsMenu.hpp
		src/SokuMod/OptionsMenu.cpp
		src/SokuMod/OptionsMenu.hpp
		src/SokuMod/LobbyData.cpp
		src/SokuMod/LobbyData.hpp
		src/SokuMod/RelativeRatings.cpp
		src/SokuMod/RelativeRatings.hpp
		src/SokuMod/SmallHostlist.cpp
		src/SokuMod/SmallHostlist.hpp
		src/SokuMod/BackgroundHost.cpp
		src/SokuMod/createUTFTexture.cpp
		src/SokuMod/createUTFTexture.hpp
		src/SokuMod/ipv6map.cpp
		src/Common/encodingConverter.cpp
		src/Common/encodingConverter.hpp
		src/Common/shiftJISConvTable.inl
		src/Common/shiftJISReverseConvTable.inl
	)
	target_compile_options(SokuLobbiesMod PRIVATE /Zi /utf-8)
    option(SOKU_CLIENT_RELEASE_HARDENING "Enable release link-time optimization and private-symbol path hygiene" ON)
    if(SOKU_CLIENT_RELEASE_HARDENING)
        set_property(TARGET SokuLobbiesMod PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
        target_link_options(SokuLobbiesMod PRIVATE "$<$<CONFIG:Release>:/PDBALTPATH:SokuLobbiesMod.pdb>")
    endif()

	target_compile_definitions("SokuLobbiesMod" PRIVATE DIRECTINPUT_VERSION=0x0800 _CRT_SECURE_NO_WARNINGS)
	if (SOKU_SPECTATOR_TEST_CLIENT)
		target_compile_definitions(SokuLobbiesMod PRIVATE SOKU_SPECTATOR_TEST_CLIENT=1)
	endif()
	option(SOKU_RATINGS_DIAGNOSTICS "Enable player rating diagnostic logs in any build configuration" OFF)
	option(SOKU_CLIENT_PERFORMANCE "Enable bounded asynchronous client frame performance diagnostics" OFF)
	option(SOKU_RATINGS_NETWORK_PROBE "Run one-time rating HTTPS comparison probes after a transport failure" OFF)
	target_sources(SokuLobbiesMod PRIVATE src/SokuMod/RatingsNetworkDiagnostics.cpp)
	target_sources(SokuLobbiesMod PRIVATE src/SokuMod/ClientPerformance.cpp)
	target_sources(SokuLobbiesMod PRIVATE src/SokuMod/ClientRenderDiagnostics.cpp)
	target_sources(SokuLobbiesMod PRIVATE src/SokuMod/RooftopFireworksRenderer.cpp src/SokuMod/RooftopFireworksAudio.cpp src/SokuMod/RooftopFireworksAudioWin.cpp)
	target_link_libraries(SokuLobbiesMod winmm)
	target_compile_definitions(SokuLobbiesMod PRIVATE $<$<BOOL:${SOKU_CLIENT_PERFORMANCE}>:SOKU_CLIENT_PERFORMANCE=1>)
	target_link_libraries(SokuLobbiesMod $<$<BOOL:${SOKU_CLIENT_PERFORMANCE}>:psapi>)
	target_compile_definitions(SokuLobbiesMod PRIVATE
		$<$<OR:$<CONFIG:Debug>,$<BOOL:${SOKU_RATINGS_DIAGNOSTICS}>,$<BOOL:${SOKU_RATINGS_NETWORK_PROBE}>>:SOKU_RATINGS_DIAGNOSTICS=1>
		$<$<BOOL:${SOKU_RATINGS_NETWORK_PROBE}>:SOKU_RATINGS_NETWORK_PROBE=1>)
	target_link_libraries(SokuLobbiesMod $<$<BOOL:${SOKU_RATINGS_NETWORK_PROBE}>:winhttp>)
	target_link_libraries(
		SokuLobbiesMod
		SokuLib
		shlwapi
		bcrypt
		wininet
		iphlpapi
		crypt32
		shell32
		ws2_32
		d3dx9
		imm32
		ole32
		version
		CURL::libcurl
		mbedtls_shim
	)
	target_link_directories(SokuLobbiesMod PRIVATE lib)
	target_include_directories(SokuLobbiesMod PRIVATE lib/include)
	target_compile_definitions(SokuLobbiesMod PRIVATE _LOBBYNOLOG=1)

	option(SOKULOBBIES_BUILD_TESTS "Build SokuLobbies unit tests" OFF)
	if (SOKULOBBIES_BUILD_TESTS)
		enable_testing()
		add_executable(SokuLobbiesIniConfigTests
			tests/IniConfigTests.cpp
			src/SokuMod/IniConfig.cpp
			src/SokuMod/IniConfig.hpp
		)
		add_test(NAME SokuLobbiesIniConfigTests COMMAND SokuLobbiesIniConfigTests)
        foreach(name simulation timeline show_boundary)
            add_executable(Fireworks_${name}_Tests tests/fireworks_${name}_tests.cpp)
            target_include_directories(Fireworks_${name}_Tests PRIVATE src/SokuMod)
            add_test(NAME Fireworks_${name} COMMAND Fireworks_${name}_Tests)
            set_tests_properties(Fireworks_${name} PROPERTIES TIMEOUT 120)
        endforeach()


	endif()
endif()


if (MSVC)
	SET(CMAKE_EXE_LINKER_FLAGS_RELEASE "${CMAKE_EXE_LINKER_FLAGS_RELEASE} /DEBUG /OPT:REF /OPT:ICF")
	SET(CMAKE_MODULE_LINKER_FLAGS_RELEASE "${CMAKE_MODULE_LINKER_FLAGS_RELEASE} /DEBUG /OPT:REF /OPT:ICF")
	SET(CMAKE_SHARED_LINKER_FLAGS_RELEASE "${CMAKE_SHARED_LINKER_FLAGS_RELEASE} /DEBUG /OPT:REF /OPT:ICF")
endif()
