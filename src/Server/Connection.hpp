//
// Created by PinkySmile on 01/10/2022.
//

#ifndef SOKULOBBIES_CONNECTION_HPP
#define SOKULOBBIES_CONNECTION_HPP


#include <optional>
#include <Packet.hpp>
#include <SFML/Network.hpp>
#include <thread>
#include <functional>
#include <chrono>
#include "LobbyNetwork.hpp"
#include <mutex>
#include <unordered_set>
#include <atomic>
#include <deque>
#include <vector>
#include <array>
#include "MessageAdmission.hpp"
#include "IdleTracking.hpp"
#include "OutboundQueue.hpp"
#include "FanoutBudget.hpp"
#include "StateExecutor.hpp"
#include "NetworkReactor.hpp"

class Connection : public std::enable_shared_from_this<Connection> {
public:
	struct LobbyInfo {
		std::string name;
		uint8_t maxPlayers = 0;
		uint8_t currentPlayers = 0;
	};
	struct Room {
		std::string ip;
		unsigned short port = 0;
		std::string ipv6;
		unsigned short port6 = 0;
	};
	struct AutoKickSnapshot {
		std::chrono::seconds inactiveFor{0};
		std::chrono::seconds serverInactiveFor{0}, clientReportAge{0}, clientReportedIdle{0};
		bool clientReportPresent = false, clientReportFresh = false, clientExempt = false;
		std::chrono::seconds stateAge{0};
		bool battleSeatExempt = false;
		bool activeMatchExempt = false;
		bool directMatchExempt = false;
		bool exempt() const { return battleSeatExempt || activeMatchExempt || directMatchExempt; }
		bool detachedMatchExempt = false;
		bool detachedContext = false;
		std::chrono::seconds detachedMatchRemaining{0};
		uint64_t matchGeneration = 0;
		Lobbies::BattleStatus reportedStatus = Lobbies::BATTLE_STATUS_IDLE;
		std::string lastActivityReason;
		std::string lastStateReason;
		bool nonPlayingPending = false;
		std::chrono::seconds nonPlayingFor{0};
	};
	struct NetworkSnapshot {
		std::chrono::seconds receiveIdle{0};
		std::chrono::seconds sendStall{0};
		size_t queuedBytes = 0;
		size_t peakQueuedBytes = 0;
		std::chrono::milliseconds oldestQueuedFor{0};
		uint64_t receivedBytes = 0;
		uint64_t sentBytes = 0;
		uint64_t receivedPackets = 0;
		std::chrono::microseconds maxHandlerTime{0};
		MessageAdmission::Snapshot messages;
		size_t queuedFrames = 0;
		uint64_t shedChat = 0, shedPosition = 0, coalescedPosition = 0, fanoutDropped = 0;
		uint64_t receiveSlices = 0;
		uint64_t controlDropped = 0;
		uint64_t token = 0, session = 0, stateApplied = 0, stateStale = 0, ingressPauses = 0;
		bool closing = false;
		std::string closeReason;
		std::string transportFailure;
	};

private:
	const char *_password;
	std::atomic_bool _connected{true};
	std::atomic_bool _init{false};
	std::atomic_bool _shortMessages{false};
	std::atomic_bool _closing{false};
	uint32_t _id = 0;
	Lobbies::Soku2VersionInfo _soku2Infos{};
	unsigned char _versionString[16]{};
	unsigned long long _uniqueId = 0;
	std::string _name;
	std::string _realName;
	std::unique_ptr<sf::TcpSocket> _socket;
	const sf::IpAddress _remoteIp;
	const unsigned short _remotePort;
	const uint64_t _token;
	std::shared_ptr<StateExecutor> _state;
	mutable std::recursive_mutex _stateMutex;
	std::atomic<uint64_t> _session{0}, _stateApplied{0}, _stateStale{0}, _ingressPauses{0};
	uint64_t _ingressSession = 0;
	bool _ingressInLobby = false;
	OutboundQueue::Payload _pendingInbound;
	bool _closeDrained = false, _cleanupPosted = false;
	std::atomic_bool _cleanupDone{false};
#ifdef __linux__
	std::shared_ptr<NetworkReactor> _reactor;
	bool _reactorStarted = false, _reactorDone = false;
	std::mutex _transportMutex;
	std::condition_variable _transportClosed;
	std::array<char, sizeof(Lobbies::Packet) * 6> _receiveBuffer{};
	size_t _bufferedBytes = 0;
	bool _bufferedWork = false, _graceLogged = false;
	int64_t _ingressPausedAt = 0, _receivePauseCreditMs = 0;
	std::chrono::steady_clock::time_point _closeDrainDeadline{};
	NetworkReactor::Interest _reactorStep(uint32_t events);
	void _transportFinished();
	friend class NetworkReactor;
#endif
	mutable std::mutex _sendMutex;
	OutboundQueue _outbound;
	std::chrono::steady_clock::time_point _sendLastProgress{};
	std::chrono::steady_clock::time_point _lastChatGapNotice{};
	std::atomic<int64_t> _lastReceiveMs{0};
	std::atomic<uint64_t> _receivedBytes{0}, _sentBytes{0}, _receivedPackets{0};
	std::atomic<int64_t> _maxHandlerUs{0};
	std::atomic<uint64_t> _receiveSlices{0}, _fanoutDropped{0};
	FanoutBudget::Source _fanoutSource; // Owned by the state executor.
	// Net-thread-only hard abuse ceilings, independent of chat throttling.
	// Movement, position/status, machine, customization, session, list query.
	std::array<FanoutBudget::Bucket, 6> _controlBudgets{{{120, 240}, {10, 30}, {20, 40}, {10, 30}, {4, 12}, {4, 12}}};
	std::atomic<uint64_t> _controlDropped{0};
	mutable std::mutex _admissionMutex;
	MessageAdmission _messageAdmission;
	std::string _closeReason;
	std::string _transportFailure;
	bool _drainBeforeClose = false;
	Lobbies::LobbySettings _settings{};
	Lobbies::PlayerCustomization _player{};
	std::thread _netThread;
	uint8_t _dir = 0;
	sf::Vector2<uint32_t> _pos = {0, 0};
	bool _posChanged = true;
	std::atomic<Lobbies::BattleStatus> _battleStatus{Lobbies::BATTLE_STATUS_IDLE};
	std::optional<uint8_t> _machineId;
	Room _room;
	mutable std::mutex _activityMutex;
	std::chrono::steady_clock::time_point _lastActivity = std::chrono::steady_clock::now();
	IdleTracking::RemoteClock _clientIdle;
	std::chrono::steady_clock::time_point _lastPlayingReport{};
	bool _directMatch = false;
	void _updateDirectMatchLocked(std::chrono::steady_clock::time_point now);
	std::chrono::steady_clock::time_point _lastAutoKickStateChange = std::chrono::steady_clock::now();
	bool _battleSeatAutoKickExempt = false;
	bool _activeMatchAutoKickExempt = false;
	bool _detachedMatchAutoKickExempt = false;
	std::chrono::steady_clock::time_point _detachedMatchAutoKickExpiresAt{};
	uint64_t _autoKickMatchGeneration = 0;
	Lobbies::BattleStatus _reportedBattleStatus = Lobbies::BATTLE_STATUS_IDLE;
	std::string _lastActivityReason = "connected";
	std::string _lastAutoKickStateReason = "connected";
	std::chrono::steady_clock::time_point _nonPlayingSince{};
	mutable std::mutex _blocklistMutex;
	std::unordered_set<std::string> _blockedNames;
	std::unordered_set<std::string> _blockedIps;
	bool _blocklistReady = false;

	void _netLoop();
	void _wakeNetwork();
	void _waitForStateSpace(size_t bytes, bool reserved = false);
	void _requestClose(const std::string &reason, const std::string &kickMessage = {}, const std::string &transportFailure = {});
	bool _finishClose();
	bool _routePacket(const Lobbies::Packet &packet, size_t &size);
	void _applyQueued(OutboundQueue::Payload packet, uint64_t session);
	static size_t _frameSize(Lobbies::Opcode opcode);
	bool _flushSends(std::string &failure);
	bool _allowControl(const Lobbies::Packet &packet, size_t available);
	void _resetLobbyActivity();
	bool _handlePacket(const Lobbies::Packet &packet, size_t &size, bool controlChecked = false);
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
	std::function<LobbyInfo ()> onPing;
	bool fireworksCapable = false;
	bool noticeBoardCapable = false;
	bool networkCapable = false;
	bool networkGradeDirty = false;
	bool opponentChatCapable = false;
	std::chrono::steady_clock::time_point networkProbeSent{};
	std::chrono::steady_clock::time_point networkNextProbe{};
	std::string networkNonce;
	LobbyNetwork::Quality networkQuality;
	std::string networkUdpToken;
	unsigned short networkUdpPort = 0;
	bool networkProbeUdp = false;
	unsigned networkUdpMisses = 0;
	std::chrono::steady_clock::time_point networkUdpRetry{};
	LobbyNetwork::DisplayGrade networkDisplayGrade;
	bool spectatorEndpointCapable = false; // State-owner only; reset on every HELLO.
	std::function<void (uint8_t dir, bool changed)> onMove;
	std::function<void (uint32_t x, uint32_t y, uint8_t dir, Lobbies::BattleStatus status, bool)> onPosition;
	std::function<void (const std::string &reason)> onDisconnect;
	std::function<bool (const Lobbies::PacketHello &hello, std::string ip, std::string &name)> onJoin;
	std::function<void (uint8_t channel, const std::string &msg)> onMessage;
	std::function<void (Lobbies::BattleStatus status)> onBattleStatus;
	std::function<void (const Lobbies::PacketSettingsUpdate &settings)> onSettingsUpdate;
	std::function<void (const Room &port)> onGameStart;
	std::function<bool (uint32_t aid)> onGameRequest;
	std::function<void ()> onArcadeLeave;

	Connection(std::unique_ptr<sf::TcpSocket> &socket, const char *password);
	~Connection();
	sf::IpAddress getIp() const;
	void kick(const std::string &msg);
	void startThread();
	void bindState(std::shared_ptr<StateExecutor> state) { _state = std::move(state); }
#ifdef __linux__
	void bindNetwork(std::shared_ptr<NetworkReactor> reactor) { _reactor = std::move(reactor); }
#endif
	uint64_t token() const { return _token; }
	uint64_t session() const { return _session.load(); }
	void waitForClose();
	bool consumeLobbyMembership();
	bool isClosing() const;
	NetworkSnapshot getNetworkSnapshot() const;
	MessageAdmission::Decision admitMessage(const std::string &message);
	void setId(uint32_t id);
	void send(const void *packet, size_t size);
	void sendShared(OutboundQueue::Payload packet, OutboundQueue::Traffic traffic = OutboundQueue::Traffic::Control, uint64_t key = 0);
	bool noteFanoutDrop();
	uint32_t getId() const;
	bool isInit() const;
	const unsigned char *getVersionString() const;
	unsigned long long getUniqueId() const;
	std::string getName() const;
	std::string getRealName() const;
	sf::Vector2<uint32_t> getPos() const;
	uint8_t getDir() const;
	Lobbies::BattleStatus getBattleStatus() const;
	void setPlaying(bool spec);
	void setNotPlaying();
	void setActiveMachine(uint8_t id);
	std::optional<uint8_t> getActiveMachine() const;
	Room getRoomInfo() const;
	void resetBlocklist();
	void addBlockedName(const std::string &name);
	void addBlockedIp(const std::string &ip);
	void finishBlocklistSync();
	bool supportsBlocklist() const;
	bool blocksOpponent(const std::string &displayName, const std::string &realName, const std::string &ip) const;
	Lobbies::Soku2VersionInfo getSoku2Version() const;
	Lobbies::LobbySettings getSettings() const;
	Lobbies::PlayerCustomization getPlayer() const;
	bool isConnected() const;
	void markActive(const std::string &reason = "activity");
	void reportClientIdle(uint64_t seconds, bool exempt);
	void setBattleSeatAutoKickExempt(bool exempt, const std::string &reason);
	void startAutoKickMatch(uint64_t generation);
	void detachAutoKickMatch(const std::string &reason);
	void clearAutoKickMatch(const std::string &reason, bool resetActivity);
	void updateAutoKickBattleStatus(Lobbies::BattleStatus status, uint64_t authorizedGeneration = 0);
	AutoKickSnapshot getAutoKickSnapshot() const;
	bool shouldAutoKick(std::chrono::steady_clock::duration timeout) const;
	friend struct ServerConnectionTestAccess;
	friend class Server;
};


#endif //SOKULOBBIES_CONNECTION_HPP
