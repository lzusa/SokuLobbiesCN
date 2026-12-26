//
// Created by PinkySmile on 01/10/2022.
//

#ifndef SOKULOBBIES_CONNECTION_HPP
#define SOKULOBBIES_CONNECTION_HPP


#include <thread>
#include <mutex>
#include <atomic>
#include <optional>
#include <functional>
#include <Packet.hpp>
#include <Vector2.hpp> //From SokuLib
#include "Player.hpp"
#include "Socket.hpp"
#include "LobbyData.hpp"
#include "ClientTransport.hpp"
#include "IdleTracking.hpp"
#include <memory>
#include <condition_variable>
#include <future>
#include "SpectatorEndpoint.hpp"

#define PLAYER_H_SPEED 8
#define PLAYER_V_SPEED 4

class Connection : public std::enable_shared_from_this<Connection> {
public:
	struct LobbyInfo {
		std::string name;
		uint8_t maxPlayers = 0;
		uint8_t currentPlayers = 0;
		bool hasPwd = false;
	};

private:
	mutable std::mutex _messagesMutex;
	mutable std::mutex _playerMutex;
	mutable std::mutex _infoMutex;
	std::thread _netThread;
	std::thread _connectThread;
	std::thread _sendThread;
	std::mutex _sendMutex;
	std::condition_variable _sendReady;
	std::deque<std::shared_ptr<std::vector<char>>> _outgoing;
	size_t _outgoingBytes = 0;
	ClientInbox _inbox;
	std::mutex _sessionMutex;
	std::deque<uint64_t> _helloSessions;
	uint64_t _receiveSession = 0;
	std::atomic<uint64_t> _session{1};
	std::atomic_bool _helloPending{false};
	std::atomic_bool _helloRequested{false};
	std::mutex _errorMutex;
	std::string _transportError;
	bool _disconnectNotified = false;
	bool _receivedKick = false;
	std::atomic_bool _retryableFailure{false};
	std::mutex _heartbeatMutex;
	Lobbies::PacketPosition _heartbeat{0, 0, 0, 0, Lobbies::BATTLE_STATUS_IDLE};
	std::atomic_bool _heartbeatReady{false};
	uint64_t _skippedChat = 0;
	std::chrono::steady_clock::time_point _lastChatNotice{};
	std::string _host;
	unsigned short _port;
	std::atomic_bool _hasConnected{false};
	std::atomic_bool _connected{true};
	std::atomic_bool _ipLookupAlive{true};
	std::future<std::pair<std::string, std::string>> _ipLookup;
	std::atomic_bool _gameInfoPending{false};
	uint64_t _gameInfoSession = 0;
	uint8_t _gameInfoMachine = 0;
	unsigned short _gameInfoPort = 0;
	bool _spectatorEndpointSupported = false;
	std::string _spectatorRequest, _spectatorLookupToken;
	std::future<SpectatorEndpoint::Report> _spectatorLookup;
	uint64_t _spectatorLookupSession = 0;
	uint8_t _spectatorLookupMachine = 0;
	std::atomic_bool _init{false};
	std::atomic_bool _spectatingArcade{false};
	std::atomic_bool _confirmedBattleSeat{false};
	std::atomic_bool _spectatingScene{false};
	std::atomic_llong _lastSpectatingAtMs{0};
	char _uniqueId[16];
	std::string _name;
	std::mutex _idleMutex;
	IdleTracking::LocalClock _idleClock;
	Socket _socket;
	LobbyInfo _info;
	Player _initParams;
	Player *_me = nullptr;
	std::optional<std::string> _pwd;
	std::map<uint32_t, uint32_t> _machines;
	std::map<uint32_t, Player> _players;
	std::vector<std::string> _messages; //TODO: properly handle channels

	static std::vector<std::function<void (Player &, const LobbyData::Avatar &)>> _playerUpdateHandles;

	void _netLoop();
	void _connectLoop();
	void _runWorker(void (Connection::*work)(), const char *label) noexcept;
	void _sendLoop();
	void _failTransport(const std::string &reason, bool retryable = false);
	void _stopTransport();
	void _publishHeartbeat();
	void _queueHeartbeat();
	void _updateIdleReport();
	void _pumpEvents(std::chrono::steady_clock::time_point deadline);
	void _finishGameInfo();
	void _updateSpectatorEndpoint();
	bool _handlePacket(const Lobbies::Packet &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketHello &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketOlleh &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketPlayerJoin &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketPlayerLeave &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketKicked &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketMove &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketPosition &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketGameRequest &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketGameStart &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketPing &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketPong &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketSettingsUpdate &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketArcadeEngage &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketArcadeLeave &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketMessage &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketImportantMessage &packet, size_t &size);
	bool _handlePacket(const Lobbies::PacketBattleStatusUpdate &packet, size_t &size);

public:
	std::function<void (const std::string &ip, unsigned short port, bool spectate)> onConnectRequest;
	std::function<void (int32_t channel, int32_t player, const std::string &msg, const std::string &senderName)> onMsg;
	std::function<void (const Player &, uint32_t id)> onArcadeEngage;
	std::function<void (const Player &, uint32_t id)> onArcadeLeave;
	std::function<void (const Lobbies::PacketOlleh &)> onConnect;
	std::function<void (const std::string &msg)> onImpMsg;
	std::function<void (const std::string &msg)> onError;
	std::function<void (const Player &)> onPlayerJoin;
	std::function<void (const Player &)> onPlayerLeave;
	std::function<unsigned short ()> onHostRequest;
	std::function<void ()> onDisconnect;
	std::mutex meMutex;
	std::mutex functionMutex;

	Connection(const std::string &host, unsigned short port, const Player &initParams);
	~Connection();
	void startThread();
	std::shared_ptr<Connection> freshTransport() const;
	std::string noticeScope() const { return _host + ":" + std::to_string(_port) + "/" + _initParams.name; }
	bool retryableFailure() const { return _retryableFailure.load(); }
	bool receivedKick() const { return _receivedKick; }
	void joinTimedOut();
	void setPassword(const std::string &pwd);
	void setInitialPlayer(const Player &player); // Game thread, before requesting HELLO.
	void error(const std::string &msg);
	void connect();
	void disconnect();
	void send(const void *packet, size_t size);
	bool isInit() const;
	bool isConnected() const;
	const LobbyInfo getLobbyInfo() const;
	bool sendGameInfo();
	bool hasConnected() const;
	Player *getMe();
	const Player *getMe() const;
	std::vector<Player> getPlayers() const;
	std::vector<std::string> getMessages() const;
	void updatePlayers(const std::vector<LobbyData::Avatar> &avatars);
	void setSpectatingScene(bool spectating);
	void setConfirmedBattleSeat(bool seated) { _confirmedBattleSeat = seated; }
	static void pumpNetworkEvents();
private:
	void _sendHello();
};


#endif //SOKULOBBIES_CONNECTION_HPP
