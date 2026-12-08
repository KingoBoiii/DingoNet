outputdir = "%{cfg.buildcfg}-%{cfg.system}-%{cfg.architecture}"

workspace "DingoNet"
	configurations { "Debug", "Release", "Distribution" }
	startproject "DingoNet-Tests"
	language "C++"
	cppdialect "C++20"
	staticruntime "Off"
	architecture "x86_64"
	multiprocessorcompile "On"
	debugformat "c7"
	warnings "Extra"
	fatalwarnings { "All" }

	filter "system:windows"
		toolset "v145"
		systemversion "latest"
		defines { "DN_PLATFORM_WINDOWS" }
		buildoptions { "/utf-8" }

	filter "system:linux"
		toolset "gcc"
		defines { "DN_PLATFORM_LINUX" }

	filter "configurations:Debug"
		runtime "Debug"
		symbols "On"
		defines { "DN_DEBUG" }

	filter "configurations:Release"
		runtime "Release"
		optimize "On"
		symbols "On"
		defines { "DN_RELEASE" }

	filter "configurations:Distribution"
		runtime "Release"
		optimize "On"
		symbols "Off"
		defines { "DN_DIST" }

	filter {}

project "DingoNet"
	kind "StaticLib"
	-- A game or engine module may link the library into a shared object.
	pic "On"
	targetdir ("%{wks.location}/build/bin/" .. outputdir .. "/%{prj.name}")
	objdir ("%{wks.location}/build/bin-int/" .. outputdir .. "/%{prj.name}")

	files
	{
		"include/DingoNet/**.h",
		"src/**.h",
		"src/**.cpp",
		"vendor/enet/*.c",
		"vendor/enet/include/enet/*.h"
	}

	includedirs
	{
		"include",
		"src"
	}

	externalincludedirs { "vendor/enet/include" }

	filter "files:vendor/enet/**"
		warnings "Off"

	filter { "system:windows", "files:vendor/enet/**" }
		forceincludes { "Platform/EnetLink.h" }

	filter "system:windows"
		removefiles { "src/Platform/PosixSocket.cpp", "vendor/enet/unix.c" }

	filter "system:linux"
		removefiles { "src/Platform/WinSocket.cpp", "vendor/enet/win32.c" }
		defines
		{
			"HAS_POLL", "HAS_FCNTL", "HAS_SOCKLEN_T", "HAS_MSGHDR_FLAGS",
			"HAS_GETADDRINFO", "HAS_GETNAMEINFO", "HAS_INET_PTON", "HAS_INET_NTOP"
		}

	filter {}

project "DingoNet-Tests"
	kind "ConsoleApp"
	location "tests"
	targetdir ("%{wks.location}/build/bin/" .. outputdir .. "/%{prj.name}")
	objdir ("%{wks.location}/build/bin-int/" .. outputdir .. "/%{prj.name}")

	files
	{
		"tests/**.h",
		"tests/**.cpp"
	}

	removefiles { "tests/steam/**" }

	includedirs
	{
		"include",
		"src"
	}

	links { "DingoNet" }

newoption
{
	trigger = "steam-sdk",
	value = "PATH",
	description = "Steamworks SDK root (holding public/): adds DingoNet-SteamTests"
}

if _OPTIONS["steam-sdk"] then
	project "DingoNet-SteamTests"
		kind "ConsoleApp"
		location "tests"
		targetdir ("%{wks.location}/build/bin/" .. outputdir .. "/%{prj.name}")
		objdir ("%{wks.location}/build/bin-int/" .. outputdir .. "/%{prj.name}")

		files
		{
			"steam/SteamTransport.h",
			"steam/SteamTransport.cpp",
			"steam/SteamEndReason.h",
			"steam/SteamSocketsTransport.h",
			"steam/SteamSocketsTransport.cpp",
			"steam/OnlineTransport.h",
			"steam/OnlineTransport.cpp",
			"tests/steam/**.cpp",
			"tests/steam/**.h",
			"tests/*.h",
			"tests/Main.cpp",
			"tests/NetCheck.cpp"
		}

		includedirs
		{
			"include",
			"src",
			"steam",
			"tests"
		}

		externalincludedirs { path.join(path.getabsolute(_OPTIONS["steam-sdk"]), "public") }
		externalwarnings "Off"
		-- The tests stand in for steam_api's callback registration, so nothing links the SDK's library.
		defines { "STEAM_API_NODLL" }

		links { "DingoNet" }
end
