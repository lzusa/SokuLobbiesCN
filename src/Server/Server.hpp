//
// Created by PinkySmile on 01/10/2022.
//

#ifndef SOKULOBBIES_SERVER_HPP
#define SOKULOBBIES_SERVER_HPP


#include "FireworksControl.hpp"
#include "NoticeBoard.hpp"
#include <mutex>
#include <memory>
#include <string>
#include <chrono>
#include <array>
#include <map>
#include <vector>
#include <Packet.hpp>
#include "Connection.hpp"
#include "SpectatorEndpoint.hpp"
#include <SFML/Network/UdpSocket.hpp>

struct BanEntry {
	unsigned long long uniqueId;
	char profileName[33];
	char ip[22];
	char reason[128];
};

class Server {
private:
	std::shared_ptr<StateExecutor> _state = std::make_shared<StateExecutor>();
#ifdef __linux__
	std::shared_ptr<NetworkReactor> _network = std::make_shared<NetworkReactor>();
#endif
	std::atomic_bool _opened{true};
	unsigned short _port = 0;
	Lobbies::LobbyBackground _background = Lobbies::LOBBY_BACKGROUND_CLASSIC;
	const char *_password = nullptr;
	Connection::LobbyInfo _infos;
#ifdef __linux__
	template<class T> struct InheritedSocket : T {
		void adopt(int fd) { this->setBlocking(false); this->create(fd); }
	};
	InheritedSocket<sf::TcpListener> _listener;
	InheritedSocket<sf::UdpSocket> _networkUdp;
	int _control = -1;
	bool _managedStartup();
	void _pollControl();
	bool _protectedSession() const;
	struct Archive;
	void _transfer(Archive &a);
#else
	sf::TcpListener _listener;
	sf::UdpSocket _networkUdp;
#endif
	bool _networkUdpBound = false;
	std::chrono::steady_clock::time_point _nextNetworkGradePublish{};
	std::chrono::steady_clock::time_point _nextNetworkGradeRefresh{};
	void _receiveNetworkUdp(const std::vector<std::shared_ptr<Connection>> &clients);
	void _publishNetworkGrades(const std::vector<std::shared_ptr<Connection>> &clients,
		bool refresh, Connection *snapshot = nullptr);
	std::vector<std::shared_ptr<Connection>> _connections;
	FanoutBudget _fanoutBudget;
	// A machine membership belongs to one lobby session, not a reusable wire ID.
	struct Participant {
		std::weak_ptr<Connection> connection;
		uint64_t generation = 0;
		Participant() = default;
		Participant(Connection *c) { if (c) { connection = c->shared_from_this(); generation = c->session(); } }
		std::shared_ptr<Connection> lock() const {
			auto c = connection.lock();
			return c && c->isConnected() && c->session() == generation ? c : nullptr;
		}
		explicit operator bool() const { return !!lock(); }
		std::shared_ptr<Connection> operator->() const { return lock(); }
		bool operator==(const Connection *c) const { return lock().get() == c; }
		bool operator!=(const Connection *c) const { return !(*this == c); }
		bool operator==(const Participant &p) const { return lock() == p.lock(); }
		friend bool operator==(const Connection *c, const Participant &p) { return p == c; }
	};
	struct MachineState {
		std::array<Participant, 2> players{};
		std::vector<Participant> spectators;
		bool gameInProgress = false;
		Participant host;
		uint64_t matchGeneration = 0;
		std::array<SpectatorEndpoint::Report, 2> spectatorEndpoints{};
	};
	std::vector<BanEntry> _banList;
	std::thread _mainServerThread;
	std::map<uint8_t, MachineState> _machines;
	std::vector<std::string> _bannedWords;
	bool _autoKickEnabled = false;
	std::chrono::minutes _autoKickTimeout{0};
	std::chrono::steady_clock::time_point _lastAutoKickCheck = std::chrono::steady_clock::now();
	uint64_t _nextMatchGeneration = 1;
	uint64_t _spectatorInstance = 0;
	std::chrono::steady_clock::time_point _lastSpectatorPublish{};
	struct RecentOpponent {
		std::string name;
		std::string ip;
		std::chrono::steady_clock::time_point expiresAt;
	};
	std::map<uint64_t, RecentOpponent> _recentOpponents; // Transport tokens, never reusable wire IDs.

	void _processCommands(Connection *author, const std::string &msg);
	std::string _sanitizeName(const std::string &name, const Connection *con);
	void _prepareConnectionHandlers(Connection &connection, unsigned restoredId = 0);
	std::vector<std::shared_ptr<Connection>> _recipients(uint32_t exceptId = 0, const Connection *except = nullptr);
	void _broadcast(const void *packet, size_t size, OutboundQueue::Traffic traffic = OutboundQueue::Traffic::Control,
		uint64_t key = 0, uint32_t exceptId = 0, const Connection *except = nullptr);
	bool _broadcastChat(Connection &source, const Lobbies::PacketMessage &packet);
	bool _startRoom(MachineState &machine, Connection &joiningPlayer);
	void _registerToMainServer();
	void _publishSpectatorSnapshot();
	void _requestSpectatorEndpoints(MachineState &machine);
	std::string _makeSpectatorSnapshot();
	void _refreshAnnouncement();
	std::string _infoContent;
	NoticeBoard::Notice _notice;
	void _updateNotice(NoticeBoard::Notice notice);
	void _sendNotice(Connection &connection);
	FireworksControl::State _fireworksState;
	void _fireworksCmd(Connection *author,const std::vector<std::string> &args);
	std::vector<std::string> _parseCommand(const std::string &msg);
	bool _onPlayerJoinArcade(Connection &connection, unsigned id, bool force = false);
	void _leaveArcade(Connection &connection, bool connectionLost = false);
	void _checkInactivePlayers();
	void _updateNetworkQuality();
	void _shutdownConnections(const std::string &reason);
	void _updateAutoKickBattleStatus(Connection &connection, Lobbies::BattleStatus status);
	void _processBlocklistControl(Connection &author, const std::vector<std::string> &args);

	static void sendSystemMessageTo(Connection *recipient, const std::string &msg, unsigned color);

	struct Cmd {
		std::string usage;
		std::string description;
		void (Server::*callback)(Connection *author, const std::vector<std::string> &args);
	};

	static const std::map<std::string, Cmd> _commands;
	static const std::map<std::string, Cmd> _adminCommands;
	friend struct ServerTestAccess;

	Connection *_findPlayer(uint32_t id);
	Connection *_findPlayer(const std::string &name);

	//Cmd
	void _helpCmd(Connection *author, const std::vector<std::string> &args);
	void _joinCmd(Connection *author, const std::vector<std::string> &args);
	void _listCmd(Connection *author, const std::vector<std::string> &args);
	void _teleportCmd(Connection *author, const std::vector<std::string> &args);
	void _msgCmd(Connection *author, const std::vector<std::string> &args);
	void _reportCmd(Connection *author, const std::vector<std::string> &args);

	//Admin cmd
	void _banCmd(Connection *author, const std::vector<std::string> &args);
	void _banipCmd(Connection *author, const std::vector<std::string> &args);
	void _kickCmd(Connection *author, const std::vector<std::string> &args);
	void _sayCmd(Connection *author, const std::vector<std::string> &args);
	void _warnCmd(Connection *author, const std::vector<std::string> &args);
	void _startAutoKickCmd(Connection *author, const std::vector<std::string> &args);
	void _stopAutoKickCmd(Connection *author, const std::vector<std::string> &args);
	void _checkAutoKickCmd(Connection *author, const std::vector<std::string> &args);
	void _checkConnectionsCmd(Connection *author, const std::vector<std::string> &args);

public:
	Server();
	~Server();
	void run(unsigned short port, unsigned maxPlayers, const std::string &name, const char *password,
		Lobbies::LobbyBackground background = Lobbies::LOBBY_BACKGROUND_MANSION_V2);
	void close();
};


#endif //SOKULOBBIES_SERVER_HPP
