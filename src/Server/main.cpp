#include <iostream>
#include <mutex>
#include <csignal>
#include <cstring>
#include <cstdlib>
#include <limits>
#include "Server.hpp"
#include "AsyncLog.hpp"

std::mutex logMutex;
static Server *serv = nullptr;

static bool readLobbyBackground(Lobbies::LobbyBackground &background)
{
	const char *value = std::getenv("SOKU_LOBBY_LAYOUT");
	if (value && std::strcmp(value, "classic") == 0) {
		background = Lobbies::LOBBY_BACKGROUND_CLASSIC;
		return true;
	}
	if (!value || !*value || std::strcmp(value, "mansion-v2") == 0) {
		background = Lobbies::LOBBY_BACKGROUND_MANSION_V2;
		return true;
	}
	std::cerr << "SOKU_LOBBY_LAYOUT must be classic or mansion-v2." << std::endl;
	return false;
}

template<class Char>
static unsigned parsePlayerSlots(const Char *arg)
{
	constexpr auto maxSlots = std::numeric_limits<decltype(Lobbies::PacketPong::maxPlayers)>::max();
	unsigned slots = 0;
	for (; *arg >= '0' && *arg <= '9'; ++arg) {
		slots = slots * 10 + (*arg - '0');
		if (slots > maxSlots)
			break;
	}
	if (*arg || slots == 0 || slots > maxSlots) {
		std::cerr << "Max players must be an integer from 1 to " << static_cast<unsigned>(maxSlots) << "." << std::endl;
		return 0;
	}
	return slots;
}

void s(int)
{
	if (serv)
		serv->close();
	serv = nullptr;
}

#ifdef _UTF16
#include <encodingConverter.hpp>

void displayHelp(const wchar_t *prog)
{
	std::cout << prog << " <port> <max players> <name> [password]" << std::endl;
}

int wmain(int argc, const wchar_t *argv[])
{
	if (argc == 5) {
		for (const wchar_t *p = argv[4]; *p; p++)
			if (*p >= 127 || *p < ' ') {
				std::cout << "Your password may only contain english characters and symbols." << std::endl;
				return EXIT_FAILURE;
			}
		if (wcslen(argv[4]) > sizeof(Lobbies::PacketHello::password)) {
			std::cout << "Your password must be shorter than " << sizeof(Lobbies::PacketHello::password) << " characters." << std::endl;
			return EXIT_FAILURE;
		}
		std::cout << "Password protection enabled." << std::endl;
	} else if (argc != 4) {
		displayHelp(argv[0]);
		return EXIT_FAILURE;
	}
	const auto slots = parsePlayerSlots(argv[2]);
	Lobbies::LobbyBackground background;
	if (!slots || !readLobbyBackground(background))
		return EXIT_FAILURE;
	signal(SIGINT, s);

	Server server;
#ifdef _DEBUG
	debugLogLine() << "[debug-build] build=" << __DATE__ << " " << __TIME__ << " protocol unchanged; debug diagnostics enabled";
#endif
	char pwd[sizeof(Lobbies::PacketHello::password) + 1];

	if (argv[4]) {
		memset(pwd, 0, sizeof(pwd));
		for (auto ptr = pwd; *argv[4]; ptr++, argv[4]++)
			*pwd = *argv[4];
	}
	serv = &server;
	server.run(
		std::stoul(argv[1]),
		slots,
		convertEncoding<wchar_t, char, UTF16Decode, UTF8Encode>(argv[3]),
		argv[4] ? pwd : nullptr,
		background
	);
	return EXIT_SUCCESS;
}
#else
void displayHelp(const char *prog)
{
	std::cout << prog << " <port> <max players> <name> [password]" << std::endl;
}

int main(int argc, const char *argv[])
{
	if (argc == 5) {
		for (const char *p = argv[4]; *p; p++)
			if (*p >= 127 || *p < ' ') {
				std::cout << "Your password may only contain english characters and symbols." << std::endl;
				return EXIT_FAILURE;
			}
		if (strlen(argv[4]) > sizeof(Lobbies::PacketHello::password)) {
			std::cout << "Your password must be shorter than " << sizeof(Lobbies::PacketHello::password) << " characters." << std::endl;
			return EXIT_FAILURE;
		}
		std::cout << "Password protection enabled." << std::endl;
	} else if (argc != 4) {
		displayHelp(argv[0]);
		return EXIT_FAILURE;
	}
	const auto slots = parsePlayerSlots(argv[2]);
	Lobbies::LobbyBackground background;
	if (!slots || !readLobbyBackground(background))
		return EXIT_FAILURE;
	signal(SIGINT, s);

	Server server;
#ifdef _DEBUG
	debugLogLine() << "[debug-build] build=" << __DATE__ << " " << __TIME__ << " protocol unchanged; debug diagnostics enabled";
#endif

	serv = &server;
	server.run(std::stoul(argv[1]), slots, argv[3], argv[4], background);
	return EXIT_SUCCESS;
}
#endif
