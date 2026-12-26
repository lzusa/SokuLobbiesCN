//
// Created by PinkySmile on 01/10/2022.
//

#include <iostream>
#include <future>
#include <mutex>
extern std::mutex logMutex;
#include <memory>
#include <cstring>
#include <fstream>
#include <cstdlib>
#include <algorithm>
#include <limits>
#include <random>
#include <nlohmann/json.hpp>
#ifdef _WIN32
#include <shlwapi.h>
#endif
#include <future>
#include "Server.hpp"
#include "NoticeFile.hpp"
#include "LobbyNetwork.hpp"
#include "ShortLobbyMessage.hpp"
#include "OpponentChat.hpp"
#include "Utils.hpp"
#include "AsyncLog.hpp"

#ifdef _DEBUG
#define DEBUG_COLOR 0x404040
#define sendDebug(m) do { \
Lobbies::PacketMessage msg{DEBUG_COLOR, 0, "[DEBUG] " + std::string(m)}; \
connection.send(&msg, sizeof(msg));\
} while (0)
#else
#define sendDebug(_)
#endif

constexpr uint8_t SR_SWR[16] = {
	0x64, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t SR[16] = {
	0x6F, 0x53, 0xD5, 0x29,
	0xFA, 0xC9, 0x60, 0x18,
	0x85, 0x9C, 0x21, 0xE2,
	0x71, 0x36, 0x70, 0x9F
};
constexpr uint8_t VN_SWR[16] = {
	0x6E, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t VN[16] = {
	0x46, 0xC9, 0x67, 0xC8,
	0xAC, 0xF2, 0x44, 0x4D,
	0xB8, 0xB1, 0xEC, 0xEE,
	0xD4, 0xD5, 0x40, 0x4A
};
constexpr uint8_t GR_SWR[16] = {
	0x69, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t GR[16] = {
	0x69, 0xC9, 0x67, 0xC8,
	0xAC, 0xF2, 0x44, 0x4D,
	0xB8, 0xB1, 0xEC, 0xEE,
	0xD4, 0xD5, 0x40, 0x4A
};
constexpr uint8_t GRCN_SWR[16] = {
	0x6A, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t GRCN[16] = {
	0x6A, 0xC9, 0x67, 0xC8,
	0xAC, 0xF2, 0x44, 0x4D,
	0xB8, 0xB1, 0xEC, 0xEE,
	0xD4, 0xD5, 0x40, 0x4A
};
constexpr uint8_t GR6_SWR[16] = {
	0x6B, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t GR6[16] = {
	0x6B, 0xC9, 0x67, 0xC8,
	0xAC, 0xF2, 0x44, 0x4D,
	0xB8, 0xB1, 0xEC, 0xEE,
	0xD4, 0xD5, 0x40, 0x4A
};
constexpr uint8_t GRCN6_SWR[16] = {
	0x6C, 0x73, 0x65, 0xD9,
	0xFF, 0xC4, 0x6E, 0x48,
	0x8D, 0x7C, 0xA1, 0x92,
	0x31, 0x34, 0x72, 0x95
};
constexpr uint8_t GRCN6[16] = {
	0x6C, 0xC9, 0x67, 0xC8,
	0xAC, 0xF2, 0x44, 0x4D,
	0xB8, 0xB1, 0xEC, 0xEE,
	0xD4, 0xD5, 0x40, 0x4A
};
const uint8_t *versions[] = {
	SR_SWR,
	SR,
	VN_SWR,
	VN,
	GR_SWR,
	GR,
	GRCN_SWR,
	GRCN,
	GR6_SWR,
	GR6,
	GRCN6_SWR,
	GRCN6
};
const char * const versionNames[] = { "SR", "VN", "GR", "GR-62F", "GR0.6", "GR0.6-62F" };
const char * const versionNamesFull[] = { "SokuRoll", "Vanilla", "GiuRoll", "GiuRoll-62FPS", "GiuRoll 0.6", "GiuRoll 0.6-62FPS" };

Server::Server()
{
#ifdef _DEBUG
	(void)serverDebugLog();
#endif
	(void)serverLog(); // Create the sink/worker before starting receive callbacks.
	std::random_device random;
	this->_spectatorInstance = (static_cast<uint64_t>(random()) << 32) | random();
	std::ifstream stream{"slurs.txt"};
	std::string line;

	if (stream) {
		while (std::getline(stream, line))
			this->_bannedWords.push_back(line);
	}

	_refreshAnnouncement();
}

Server::~Server()
{
	this->_opened = false;
	_shutdownConnections("Server closed");
#ifdef __linux__
	_network->stop();
#endif
	if (this->_mainServerThread.joinable())
		this->_mainServerThread.join();
	_state->stop();
}

static std::future<std::string> readLine()
{
	std::promise<std::string> promise;
	auto future = promise.get_future();
	std::thread thread([](std::promise<std::string> p){
		std::string line;

		std::cout << "> ";
		std::cout.flush();
		std::getline(std::cin, line);
		p.set_value(line);
	}, std::move(promise));

	thread.detach();
	return future;
}


void Server::run(unsigned short port, unsigned maxPlayers, const std::string &name, const char *password,
	Lobbies::LobbyBackground background)
{
#ifndef _DEBUG
	try {
#endif
		std::unique_ptr<sf::TcpSocket> socket = std::make_unique<ServerTcpSocket>();
		auto future = readLine();

		_state->invoke([&] {
			this->_password = password;
			this->_port = port;
			this->_background = background;
			this->_infos.maxPlayers = maxPlayers;
			this->_infos.currentPlayers = 0;
			this->_infos.name = name;
		});
	#ifndef _LOBBYNOLOG
		logMutex.lock();
		logLine() << "Listening on port " << port << std::endl;
		logMutex.unlock();
	#endif
		bool localOnly = false;
#ifdef __linux__
		if (std::getenv("SOKU_HANDOFF_FD"))
			localOnly = _managedStartup();
		else
#endif
		{
			if (this->_listener.listen(port) != sf::Socket::Done)
				return;
			this->_listener.setBlocking(false);
			_networkUdpBound = _networkUdp.bind(port) == sf::Socket::Done;
			_networkUdp.setBlocking(false);
		}
		if (!localOnly) this->_registerToMainServer();
		while (this->_opened) {
#ifdef __linux__
			if (_control >= 0) _pollControl();
#endif
			if (sf::Socket::Done == this->_listener.accept(*socket)) {
				auto addr = socket->getRemoteAddress();

			#ifndef _LOBBYNOLOG
				logMutex.lock();
				logLine() << "New connection from " << addr.toString() << ":" << socket->getRemotePort() << std::endl;
				logMutex.unlock();
			#endif
				auto connection = std::make_shared<Connection>(socket, this->_password);
				_state->invoke([&] {
					this->_connections.push_back(connection);
					this->_prepareConnectionHandlers(*connection);
				});
				socket = std::make_unique<ServerTcpSocket>();
			} else
				std::this_thread::sleep_for(std::chrono::milliseconds(_networkUdpBound ? 5 : 100));

			// The owner finishes membership cleanup before transports publish disconnected.
			_state->invoke([&] {
				this->_connections.erase(std::remove_if(this->_connections.begin(), this->_connections.end(),
					[](const std::shared_ptr<Connection> &c) { return !c->isConnected(); }), this->_connections.end());
				this->_checkInactivePlayers();
				this->_updateNetworkQuality();
			});
			if (std::chrono::steady_clock::now() - this->_lastSpectatorPublish >= std::chrono::seconds(3)) {
				this->_lastSpectatorPublish = std::chrono::steady_clock::now();
				_refreshAnnouncement();
				if (!localOnly) this->_publishSpectatorSnapshot();
			}
			if (future.wait_for(std::chrono::milliseconds(_networkUdpBound ? 0 : 100)) == std::future_status::ready) {
				const auto command = future.get();
				_state->invoke([&] { this->_processCommands(nullptr, command); });
				future = readLine();
			}
		}
#ifndef _DEBUG
	} catch (std::exception &e) {
		this->_listener.close();
		this->_shutdownConnections("Internal server error: " + std::string(e.what()));
	#ifndef _LOBBYNOLOG
		logMutex.lock();
		logLine(AsyncLog::Priority::Critical) << "Fatal error " << e.what() << std::endl;
		logMutex.unlock();
	#endif
		throw;
	}
#endif
	this->_listener.close();
	this->_shutdownConnections("Server closed");
#ifndef _LOBBYNOLOG
	logMutex.lock();
	logLine() << "Server closed" << std::endl;
	logMutex.unlock();
#endif
}

void Server::_shutdownConnections(const std::string &reason)
{
	// Join transports only outside the state owner: their cleanup is queued there.
	auto connections = _state->invoke([&] {
		auto result = _connections;
		for (auto &c : result) c->kick(reason);
		return result;
	});
	for (auto &c : connections) c->waitForClose();
	_state->invoke([&] { _machines.clear(); _connections.clear(); _recentOpponents.clear(); _infos.currentPlayers = 0; });
}

std::vector<std::shared_ptr<Connection>> Server::_recipients(uint32_t exceptId, const Connection *except)
{
	_state->requireOwner();
	std::vector<std::shared_ptr<Connection>> result;

	for (const auto &c : this->_connections)
		if (c->isInit() && !c->isClosing() && c->getId() != exceptId && c.get() != except) result.push_back(c);
	return result;
}

void Server::_broadcast(const void *packet, size_t size, OutboundQueue::Traffic traffic, uint64_t key,
	uint32_t exceptId, const Connection *except)
{
	const auto payload = OutboundQueue::copy(packet, size);
	// The owner publishes HELLO and later events in one FIFO order.
	_state->requireOwner();

	const auto recipients = this->_recipients(exceptId, except);
	for (const auto &c : recipients) c->sendShared(payload, traffic, key);
}

bool Server::_broadcastChat(Connection &source, const Lobbies::PacketMessage &packet)
{
	_state->requireOwner();
	const auto payload = OutboundQueue::copy(&packet, sizeof(packet));

	const auto recipients = this->_recipients();
	if (!this->_fanoutBudget.admit(source._fanoutSource, payload->size() * recipients.size())) {
		if (source.noteFanoutDrop())
			sendSystemMessageTo(&source, "大厅消息繁忙，本条消息未广播，请稍候再试。\nLobby chat is busy. This message was not broadcast; please try again later.", 0xFFFF00);
		return false;
	}
	for (const auto &c : recipients) c->sendShared(payload, OutboundQueue::Traffic::Chat);
	return true;
}

void Server::_prepareConnectionHandlers(Connection &connection, unsigned restoredId)
{
	_state->requireOwner();
	bool ok = restoredId != 0;
	unsigned id = restoredId ? restoredId : 1;

	while (!ok) {
		ok = true;
		for (auto &c : this->_connections)
			if (c->getId() == id) {
				ok = false;
				id++;
			}
	}

	connection.onPing = [this](){
		_state->requireOwner();
		return this->_infos;
	};
	connection.onMove = [this, id](uint8_t dir, bool changed){
		_state->requireOwner();
		if (!changed)
			return;

		Lobbies::PacketMove move{id, dir};

		this->_broadcast(&move, sizeof(move), OutboundQueue::Traffic::Control, 0, id);
	};
	connection.onPosition = [this, &connection, id](uint32_t x, uint32_t y, uint8_t dir, Lobbies::BattleStatus status, bool changed){
		_state->requireOwner();
		this->_updateAutoKickBattleStatus(connection, status);
		if (!changed)
			return;

		Lobbies::PacketPosition pos{id, x, y, dir, status};

		const auto delivery = connection.getBattleStatus() == status ? OutboundQueue::Traffic::Position : OutboundQueue::Traffic::Control;
		this->_broadcast(&pos, sizeof(pos), delivery, id, id);
	};
	connection.onBattleStatus = [this, &connection, id](Lobbies::BattleStatus status){
		_state->requireOwner();
		this->_updateAutoKickBattleStatus(connection, status);
		Lobbies::PacketBattleStatusUpdate btlStatus{id, status};

		this->_broadcast(&btlStatus, sizeof(btlStatus), OutboundQueue::Traffic::Control, 0, id);
	};
	connection.onDisconnect = [this, &connection](const std::string &reason){
		_state->requireOwner();
		if (connection.isClosing()) _recentOpponents.erase(connection.token());

		{
			if (!connection.consumeLobbyMembership()) return;
		}
		{
			this->_leaveArcade(connection, true);
		}
		connection._resetLobbyActivity();

		Lobbies::PacketMessage msg{0xFFFF00, 0, connection.getName() + reason};
		Lobbies::PacketPlayerLeave leave{connection.getId()};

		logLine(AsyncLog::Priority::Critical) << escapeLogField(connection.getName()) << escapeLogField(reason) << std::endl;
		const auto message = OutboundQueue::copy(&msg, sizeof(msg));
		const auto departure = OutboundQueue::copy(&leave, sizeof(leave));

		const auto recipients = this->_recipients();
		{
			if (this->_infos.currentPlayers) this->_infos.currentPlayers--;
		}
		for (const auto &c : recipients) { c->sendShared(message); c->sendShared(departure); }
	};
	connection.onJoin = [this, &connection, id](const Lobbies::PacketHello &packet, std::string ip, std::string &name){
		_state->requireOwner();
		connection.spectatorEndpointCapable = false;
		connection.fireworksCapable=false;
		connection.noticeBoardCapable = (packet.settings.hostPref & Lobbies::HOSTPREF_NOTICE_BOARD) != 0;
		connection.networkCapable=false;
		connection.networkGradeDirty=false;
		connection.opponentChatCapable=false;
		connection.networkProbeSent={};
		connection.networkNextProbe={};
		connection.networkNonce.clear();
		connection.networkQuality={};
		connection.networkUdpToken.clear();
		connection.networkUdpPort=0;
		connection.networkProbeUdp=false;
		connection.networkUdpMisses=0;
		connection.networkUdpRetry={};
		connection.networkDisplayGrade={};
		if (this->_background == Lobbies::LOBBY_BACKGROUND_MANSION_V2 &&
			!(packet.settings.hostPref & Lobbies::HOSTPREF_MANSION_V2)) {
			connection.kick("This lobby requires the updated SokuLobbies client and mansion assets.");
			return false;
		}
		if (this->_infos.currentPlayers >= this->_infos.maxPlayers) {
			connection.kick("Server is full");
			return false;
		}

		auto it = std::find_if(this->_banList.begin(), this->_banList.end(), [&connection, &ip](BanEntry entry){
			return entry.ip == connection.getIp().toString();
		});
		//bool foundVersion = false;

		if (it != this->_banList.end()) {
			logLine() << connection.getName() << " (" << connection.getIp() << ") tried to join but is banned (" << it->profileName << " " << it->ip << " " << it->reason << ")." << std::endl;
			connection.kick("You are banned from this server: " + std::string(it->reason, strnlen(it->reason, sizeof(it->reason))));
			return false;
		}
		name = std::string(packet.name, strnlen(packet.name, sizeof(packet.name)));
		name = this->_sanitizeName(name, &connection);
		/*for (int i = 0; i < sizeof(versionNames) / sizeof(*versionNames); i++) {
			if (memcmp(versions[i * 2], packet.versionString, 16) == 0) {
				name = std::string("[") + versionNames[i] + "] " + name;
				foundVersion = true;
				break;
			}
			if (memcmp(versions[i * 2 + 1], packet.versionString, 16) == 0) {
				name = std::string("[") + versionNames[i] + "-NoSWR] " + name;
				foundVersion = true;
				break;
			}
		}
		if (!foundVersion)
			name = "?? " + name;*/

		Lobbies::PacketOlleh res{this->_infos.name, name, id};
		res.bg = this->_background;
		Lobbies::PacketPlayerJoin join{id, name, packet.custom};
		std::string joinAnnouncement = connection.getName() + " has joined the lobby.";
		Lobbies::PacketMessage announcePacket{0xFFFF00, 0, joinAnnouncement};
		Lobbies::PacketMessage infoPacket{0xFFFF00, 0, _infoContent};

		const auto joined = OutboundQueue::copy(&join, sizeof(join));
		const auto announced = OutboundQueue::copy(&announcePacket, sizeof(announcePacket));
		connection.send(&res, sizeof(res));
		// send only the info content to the joining player
		connection.send(&infoPacket, sizeof(infoPacket));
		_sendNotice(connection);
		// also send the short join announcement to the joining player
		connection.send(&announcePacket, sizeof(announcePacket));

		for (auto &c : this->_connections)
			if (c->isInit()) {
				Lobbies::PacketPlayerJoin join2{c->getId(), c->getName(), c->getPlayer()};
				Lobbies::PacketPosition pos{c->getId(), c->getPos().x, c->getPos().y, c->getDir(), c->getBattleStatus()};
			c->sendShared(joined);
			// broadcast only the short join announcement to everyone
			c->sendShared(announced);
				connection.send(&join2, sizeof(join2));
				connection.send(&pos, sizeof(pos));
				if (c->getActiveMachine()) {
					Lobbies::PacketArcadeEngage engage{c->getId(), *c->getActiveMachine()};

					connection.send(&engage, sizeof(engage));
				}
			}
		this->_infos.currentPlayers++;
		connection._init.store(true);
		serverLog().push(escapeLogField(name) + " " + connection.getIp().toString() +
			" has joined the lobby.", AsyncLog::Priority::Critical);

		return true;
	};
	connection.onMessage = [this, &connection, id](uint8_t channel, const std::string &msg){
		_state->requireOwner();
		if (!connection.isInit() || connection.isClosing()) return;
		if (msg==OpponentChat::Capability) {
			connection.opponentChatCapable=true;
			return;
		}
		if (msg==LobbyNetwork::UdpCapability) {
			if (connection.networkUdpToken.empty() && _networkUdpBound) {
				std::random_device random;
				static constexpr char hex[]="0123456789abcdef";
				connection.networkUdpToken.resize(LobbyNetwork::TokenSize);
				for (auto &ch:connection.networkUdpToken) ch=hex[random() & 15];
			}
			return;
		}
		if (msg==LobbyNetwork::Capability) {
			if (connection.networkCapable) return;
			connection.networkCapable=true;
			Lobbies::PacketMessage ack{LobbyNetwork::Channel,0,"NET1"};
			connection.send(&ack,sizeof(ack));
			_publishNetworkGrades(_recipients(), true, &connection);
			return;
		}
		if (msg.compare(0,11,LobbyNetwork::Pong)==0) {
			if (connection.networkProbeUdp || connection.networkNonce.empty() || msg.size()!=11+connection.networkNonce.size() ||
				msg.compare(11,std::string::npos,connection.networkNonce)!=0)
				return;
			const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now()-connection.networkProbeSent).count();
			connection.networkNonce.clear();
			connection.networkQuality.add(static_cast<unsigned>((std::min)(elapsed,int64_t{3000})));
			return;
		}
		// Reject before command parsing, logging, activity locks or O(players)
		// broadcast work. Private messages share the public-chat allowance.
		const auto admission = connection.admitMessage(msg);
		if (!admission.allowed) {
			if (admission.disconnect) {
				connection.kick(admission.kind == MessageAdmission::Kind::BlockSync ?
					"Blacklist synchronization flood limit exceeded. Please reconnect later." :
					"Message flood limit exceeded. Please reconnect later.");
			} else if (admission.notify) {
				sendSystemMessageTo(&connection, "发送过快，本条消息或指令未处理，请稍候再试。\nRate limit: this message or command was not processed. Please wait and try again.", 0xFFFF00);
				logLine() << "[message-rate-limit] id=" << id << " kind=" << MessageAdmission::name(admission.kind) << std::endl;
			}
			return;
		}
		if(msg=="/__fwcap") {
            if(!connection.fireworksCapable) {
                connection.fireworksCapable=true;
                Lobbies::PacketMessage state{FireworksControl::Channel,0,_fireworksState.encode()};
                connection.send(&state,sizeof(state));
            }
            return;
        }
		if (IdleTracking::userActivity(msg)) {
			connection.markActive("message");
		}
		if (!msg.empty() && msg.front() == '/') {
			if (!IdleTracking::isControl(msg) && !SpectatorEndpoint::control(msg) && msg.compare(0, strlen("/__block"), "/__block") != 0 && msg != "/report" && msg.compare(0, strlen("/report "), "/report ") != 0)
				logLine() << "<" << escapeLogField(connection.getName()) << ">: " << escapeLogField(msg) << std::endl;
			return this->_processCommands(&connection, msg);
		}
		logLine() << "<" << escapeLogField(connection.getName()) << ">: " << escapeLogField(msg) << std::endl;

		auto realMessage = "[" + connection.getName() + "]: " + msg;
		Lobbies::PacketMessage msgPacket{channel, id, realMessage};

		for (auto &word : this->_bannedWords) {
			auto pos = msg.find(word);

			if (pos == std::string::npos)
				continue;
			if (pos != 0 && isalpha(static_cast<unsigned char>(msg[pos - 1])))
				continue;
			if (pos != msg.size() - word.size() && isalpha(static_cast<unsigned char>(msg[pos + word.size()])))
				continue;
			logLine() << "Message from " << escapeLogField(connection.getName()) << " has been shadow banned (" << escapeLogField(msg.substr(pos, word.size())) << ")" << std::endl;
			connection.send(&msgPacket, sizeof(msgPacket));
			return;
		}

		this->_broadcastChat(connection, msgPacket);
	};
	connection.onSettingsUpdate = [this, id](const Lobbies::PacketSettingsUpdate &settings){
		_state->requireOwner();
		Lobbies::PacketSettingsUpdate packet{id, settings.custom, {}};

		this->_broadcast(&packet, sizeof(packet));
	};
	connection.onGameStart = [&connection, this](const Connection::Room &room){
		_state->requireOwner();
		if (!connection.getActiveMachine())
			return;

		Lobbies::PacketGameStart packet{room.ip, room.port, room.ipv6, room.port6, false};

		auto machineIt = this->_machines.find(*connection.getActiveMachine());

		if (machineIt == this->_machines.end()) {
			return;
		}
		auto &machine = machineIt->second;
		if (machine.players[0] != &connection && machine.players[1] != &connection) {
			return;
		}
		machine.gameInProgress = true;
		machine.host = &connection;
		machine.matchGeneration = this->_nextMatchGeneration++;
		machine.spectatorEndpoints = {};
		if (!this->_nextMatchGeneration)
			this->_nextMatchGeneration = 1;
		if (machine.players[0] && machine.players[1]) {
			auto now = std::chrono::steady_clock::now();
			auto expiry = now + std::chrono::minutes(30);

			for (auto it = this->_recentOpponents.begin(); it != this->_recentOpponents.end();)
				if (now >= it->second.expiresAt)
					it = this->_recentOpponents.erase(it);
				else
					++it;
			this->_recentOpponents[machine.players[0]->token()] = {
				machine.players[1]->getName(), machine.players[1]->getIp().toString(), expiry
			};
			this->_recentOpponents[machine.players[1]->token()] = {
				machine.players[0]->getName(), machine.players[0]->getIp().toString(), expiry
			};
			// Send only to the two battle seats, before GAME_START on the guest.
			// A spectator's claimed battle status is irrelevant.
			for (unsigned seat = 0; seat < 2; ++seat) {
				auto player = machine.players[seat].lock();
				auto opponent = machine.players[1 - seat].lock();
				if (!player || !opponent || !player->opponentChatCapable)
					continue;
				Lobbies::PacketMessage notice{OpponentChat::Channel, 0,
					OpponentChat::encode(opponent->getId(), opponent->getName())};
				player->send(&notice, sizeof(notice));
			}
		}
		packet.spectator = false;
		const auto playerStart = OutboundQueue::copy(&packet, sizeof(packet));
		for (auto player : machine.players) {
			if (!player)
				continue;
			player->setBattleSeatAutoKickExempt(true, "game-start-seat-repair");
			player->startAutoKickMatch(machine.matchGeneration);
			if (player != &connection)
				player->sendShared(playerStart);
			else
				player->setPlaying(false);
		}
		packet.spectator = true;
		_requestSpectatorEndpoints(machine);
		const auto spectatorStart = OutboundQueue::copy(&packet, sizeof(packet));
		for (auto spectator : machine.spectators) {
			if (!spectator) continue;
			spectator->setBattleSeatAutoKickExempt(false, "spectator-game-start");
			spectator->clearAutoKickMatch("spectator-game-start", false);
			spectator->sendShared(spectatorStart);
		}

	};
	connection.onGameRequest = [&connection, this](uint32_t aid){
		_state->requireOwner();
		if (this->_background == Lobbies::LOBBY_BACKGROUND_MANSION_V2 && !Lobbies::mansionV2BattleMachine(aid)) {
			sendSystemMessageTo(&connection, "This arcade machine is not available in this lobby.", 0xFF0000);
			Lobbies::PacketArcadeLeave leave{connection.getId()};
			connection.send(&leave, sizeof(leave));
			return false;
		}
		return this->_onPlayerJoinArcade(connection, aid, true);
	};
	connection.onArcadeLeave = [&connection, this](){
		_state->requireOwner();
		if (!connection.getActiveMachine()) {
			connection.clearAutoKickMatch("explicit-arcade-leave", connection.getAutoKickSnapshot().matchGeneration != 0);
			connection.setBattleSeatAutoKickExempt(false, "explicit-arcade-leave");
			connection.setNotPlaying();

			return;
		}

		auto machine = *connection.getActiveMachine();

		Lobbies::PacketMessage msgPacket{0x00FFFF, 0, "You left arcade " + std::to_string(machine) + "."};
		connection.send(&msgPacket, sizeof(msgPacket));
		this->_leaveArcade(connection);

		Lobbies::PacketArcadeLeave leave{connection.getId()};

		this->_broadcast(&leave, sizeof(leave), OutboundQueue::Traffic::Control, 0, connection.getId());
	};
	connection.setId(id);
	connection.bindState(_state);
#ifdef __linux__
	connection.bindNetwork(_network);
#endif
	if (!restoredId) connection.startThread();
}

std::string Server::_sanitizeName(const std::string &name, const Connection *con)
{
	_state->requireOwner();
	unsigned nb = 0;
	std::string result = name;

	if (result.empty()) {
		result = name + std::to_string(nb);
		nb++;
	}
loop:

	for (auto &c : this->_connections)
		if (&*c != con && c->isConnected() && c->isInit() && !c->isClosing() && c->getName() == result) {
			result = name + std::to_string(nb);
			nb++;

			goto loop;
		}

	return result;
}

bool Server::_startRoom(MachineState &machine, Connection &joiningPlayer)
{
	_state->requireOwner();
	auto p1settings = machine.players[0]->getSettings().hostPref & Lobbies::HOSTPREF_HOST_PREF_MASK;
	auto p2settings = machine.players[1]->getSettings().hostPref & Lobbies::HOSTPREF_HOST_PREF_MASK;
	Lobbies::PacketGameRequest packet{0};

	if (p1settings == p2settings && p1settings == Lobbies::HOSTPREF_CLIENT_ONLY) {
		Lobbies::PacketImportantMessage msg{
			"Error: Cannot start the game because both you and your opponent have their hosting preference set to 'Client only'."
			"One of you needs to be able to host to start the game."
			"Either change your settings to 'No preference' or 'Host only' if you can host."
			"Otherwise, try to join someone that can host games."
		};
		Lobbies::PacketArcadeLeave leave{joiningPlayer.getId()};

		machine.players[0]->send(&msg, sizeof(msg));
		machine.players[1]->send(&msg, sizeof(msg));
		joiningPlayer.send(&leave, sizeof(leave));
		return false;
	}
	if (p1settings == p2settings && p1settings == Lobbies::HOSTPREF_HOST_ONLY) {
		Lobbies::PacketImportantMessage msg{
			"Error: Cannot start the game because both you and your opponent have their hosting preference set to 'Host only'."
		};
		Lobbies::PacketArcadeLeave leave{joiningPlayer.getId()};

		machine.players[0]->send(&msg, sizeof(msg));
		machine.players[1]->send(&msg, sizeof(msg));
		joiningPlayer.send(&leave, sizeof(leave));
		return false;
	}
	if (p1settings >= Lobbies::HOSTPREF_NO_PREF) {
		machine.players[p2settings == Lobbies::HOSTPREF_HOST_ONLY]->send(&packet, sizeof(packet));
		return true;
	}
	if (p2settings >= Lobbies::HOSTPREF_NO_PREF) {
		machine.players[p1settings == Lobbies::HOSTPREF_CLIENT_ONLY]->send(&packet, sizeof(packet));
		return true;
	}
	machine.players[p1settings != Lobbies::HOSTPREF_HOST_ONLY]->send(&packet, sizeof(packet));
	return true;
}

void Server::_processCommands(Connection *author, const std::string &msg)
{
	_state->requireOwner();
	if (msg.empty())
		return;

	try {
		auto parsed = this->_parseCommand(msg.front() == '/' ? msg.substr(1) : msg);
		if (parsed.empty()) return;
		if (author && parsed[0] == "__speccap" && parsed.size() == 1) {
			author->spectatorEndpointCapable = true;
			Lobbies::PacketMessage response{Lobbies::BLOCKLIST_CONTROL_CHANNEL, 0, "SPECCAP1"};
			author->send(&response, sizeof(response));
			for (auto &[id, machine] : _machines)
				if (machine.gameInProgress && (machine.players[0] == author || machine.players[1] == author))
					_requestSpectatorEndpoints(machine);
			return;
		}
		if (author && parsed[0] == "__specip") {
			SpectatorEndpoint::Report report;
			if (!author->spectatorEndpointCapable || !SpectatorEndpoint::parse(parsed, report)) return;
			for (auto &[id, machine] : _machines) {
				if (!machine.gameInProgress || !machine.host) continue;
				const auto token = std::to_string(_spectatorInstance) + "-" + std::to_string(machine.matchGeneration);
				if (parsed[1] != token) continue;
				for (size_t seat = 0; seat < 2; ++seat)
					if (machine.players[seat] == author) {
						// One endpoint set per player/match. A later privacy opt-out
						// is accepted, but rotating reports cannot trigger new probes.
						const auto &previous = machine.spectatorEndpoints[seat];
						if (previous.present && (!previous.allowed || report.allowed)) return;
						machine.spectatorEndpoints[seat] = std::move(report);
						return;
					}
			}
			return;
		}
		if (author && parsed[0] == "__idlecap" && parsed.size() == 1) {
			Lobbies::PacketMessage response{Lobbies::BLOCKLIST_CONTROL_CHANNEL, 0, "IDLECAP1"};
			return author->send(&response, sizeof(response));
		}
		if (author && parsed[0] == "__idle") {
			uint64_t seconds = 0;
			if (parsed.size() == 3 && IdleTracking::parseSeconds(parsed[1], seconds) &&
				(parsed[2] == "0" || parsed[2] == "1") && (parsed[2] == "0" || seconds == 0))
				author->reportClientIdle(seconds, parsed[2] == "1");
			return;
		}
		if (author && !parsed.empty() && parsed.front().compare(0, 7, "__block") == 0) {
			this->_processBlocklistControl(*author, parsed);
			return;
		}
		auto it = Server::_commands.find(parsed.front());

		if (it != Server::_commands.end()) {
			parsed.erase(parsed.begin());
			return (this->*it->second.callback)(author, parsed);
		}
		if (!author || author->getIp() == sf::IpAddress::LocalHost) {
			auto ita = Server::_adminCommands.find(parsed.front());

			if (ita != Server::_adminCommands.end()) {
				parsed.erase(parsed.begin());
				return (this->*ita->second.callback)(author, parsed);
			}
		}
		sendSystemMessageTo(author, "未知指令：" + parsed[0] + "。请使用 /help 查看可用指令。\nUnknown command \"" + parsed[0] + "\". Use /help for a list of commands.", 0xFF0000);
	} catch (std::exception &e) {
		return sendSystemMessageTo(author, "执行指令时发生严重错误，请报告此错误：" + std::string(e.what()) + "\nFatal error when executing command. Please report this error: " + e.what(), 0xFF0000);
	}
}

void Server::_processBlocklistControl(Connection &author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (args.empty())
		return;
	if (args[0] == "__blockcap") {
		Lobbies::PacketMessage response{Lobbies::BLOCKLIST_CONTROL_CHANNEL, 0, "BLOCKCAP1"};
		return author.send(&response, sizeof(response));
	}
	auto decodeHex = [](const std::string &value) {
		std::string result;
		if (value.size() % 2)
			return result;
		result.reserve(value.size() / 2);
		for (size_t i = 0; i < value.size(); i += 2) {
			auto digit = [](char c) -> int {
				if (c >= '0' && c <= '9') return c - '0';
				if (c >= 'a' && c <= 'f') return c - 'a' + 10;
				if (c >= 'A' && c <= 'F') return c - 'A' + 10;
				return -1;
			};
			auto high = digit(value[i]);
			auto low = digit(value[i + 1]);
			if (high < 0 || low < 0)
				return std::string{};
			result.push_back(static_cast<char>((high << 4) | low));
		}
		return result;
	};
	if (args[0] == "__blockreset")
		return author.resetBlocklist();
	if (args[0] == "__blockname" && args.size() == 2)
		return author.addBlockedName(decodeHex(args[1]));
	if (args[0] == "__blockipentry" && args.size() == 2)
		return author.addBlockedIp(args[1]);
	if (args[0] == "__blockready")
		return author.finishBlocklistSync();
	if (args[0] != "__blockopponentip")
		return;

	RecentOpponent opponent;
	{
		auto found = this->_recentOpponents.find(author.token());
		if (found == this->_recentOpponents.end() || std::chrono::steady_clock::now() >= found->second.expiresAt)
			return;
		opponent = found->second;
	}
	static constexpr char digits[] = "0123456789abcdef";
	std::string encodedName;
	encodedName.reserve(opponent.name.size() * 2);
	for (auto c : opponent.name) {
		auto byte = static_cast<unsigned char>(c);
		encodedName.push_back(digits[byte >> 4]);
		encodedName.push_back(digits[byte & 0xF]);
	}
	Lobbies::PacketMessage response{Lobbies::BLOCKLIST_CONTROL_CHANNEL, 0, "BLOCKIP1\t" + encodedName + "\t" + opponent.ip};
	author.send(&response, sizeof(response));
}

void Server::_registerToMainServer()
{
#ifndef _LOBBYNOLOG
	logMutex.lock();
	logLine() << "Registering lobby '" << this->_infos.name << "' to the server: " << static_cast<int>(this->_infos.maxPlayers) << " max slots" << std::endl;
	logMutex.unlock();
#endif
	this->_mainServerThread = std::thread([this]{
		sf::TcpSocket socket;
		unsigned short servPort;
		char packet[3];
		char buffer[64];

		packet[0] = 0;
		packet[1] = this->_port & 0xFF;
		packet[2] = this->_port >> 8;
#ifdef _WIN32
		GetPrivateProfileString("Lobby", "Host", "pinkysmile.fr", buffer, sizeof(buffer), "./SokuLobbies.ini");
		servPort = GetPrivateProfileInt("Lobby", "Port", 5254, "./SokuLobbies.ini");
#else
		// FIXME: This is a dirty hack for the main server since it's running on linux
		//        and only need to talk to the main server on the loopback
		//        but it would be better to use real config files instead
		strcpy(buffer, MAIN_SERVER_HOST);
		servPort = 5254;
#endif
		logLine() << "Main server is " << buffer << ":" << servPort << std::endl;
		socket.setBlocking(true);
		socket.connect(buffer, servPort, sf::seconds(3));
		socket.setBlocking(false);
		size_t offset = 0;
		while (this->_opened) {
			size_t sent = 0;
			const auto status = socket.send(packet + offset, sizeof(packet) - offset, sent);
			offset += sent;
			if (status == sf::Socket::Disconnected || status == sf::Socket::Error) {
				socket.disconnect();
				socket.setBlocking(true);
				socket.connect(buffer, servPort, sf::seconds(3));
				socket.setBlocking(false);
				offset = 0;
			}
			const int pause = offset && offset < sizeof(packet) ? 1 : 100;
			if (offset == sizeof(packet)) offset = 0;
			for (int i = 0; i < pause && this->_opened; i++)
				std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
	});
}

void Server::close()
{
	this->_opened = false;
}

void Server::_refreshAnnouncement()
{
	const char *directory = std::getenv("HOME");
	std::ifstream input(directory ? std::string(directory) + "/info.txt" : "info.txt", std::ios::binary);
	std::string content;
	if (input) { char buffer[4096]; input.read(buffer, sizeof(buffer)); content.assign(buffer, static_cast<size_t>(input.gcount())); }
	if (content.empty()) content = "公告：请注意以下规则\n1.请遵循对局礼仪，最后一局前请last，结束后请谢谢指教\n2.请勿随意esc，包括对局进行过程中和自己输了但对局为完全结束时\n3.请勿蹲起、鞭尸\n如果遇到了有关问题，请使用*report进行举报";
	auto notice = NoticeBoard::readFile(directory ? std::filesystem::path(directory) / "notice-board.txt" : "notice-board.txt");
	_state->invoke([&] {
		_infoContent = std::move(content);
		if (notice) _updateNotice(std::move(*notice));
	});
}

void Server::_updateNotice(NoticeBoard::Notice notice)
{
	_state->requireOwner();
	if (notice == _notice) return;
	_notice = std::move(notice);
	for (const auto &client : _recipients()) _sendNotice(*client);
}

void Server::_sendNotice(Connection &connection)
{
	if (!connection.noticeBoardCapable) return;
	for (const auto &frame : _notice.frames()) {
		Lobbies::PacketMessage packet{NoticeBoard::Channel, 0, frame};
		connection.send(&packet, sizeof(packet));
	}
}

void Server::_requestSpectatorEndpoints(MachineState &machine)
{
	const auto token = std::to_string(_spectatorInstance) + "-" + std::to_string(machine.matchGeneration);
	Lobbies::PacketMessage request{Lobbies::BLOCKLIST_CONTROL_CHANNEL, 0, "SPECREQ1 " + token};
	for (auto player : machine.players)
		if (player && player->spectatorEndpointCapable) player->send(&request, sizeof(request));
}

std::string Server::_makeSpectatorSnapshot()
{
	_state->requireOwner();
	nlohmann::json snapshot = {
		{"lobby", this->_port},
		{"instance", this->_spectatorInstance},
		{"games", nlohmann::json::array()}
	};
	{
		auto versionHex = [](const unsigned char *version) {
			static constexpr char digits[] = "0123456789abcdef";
			std::string result(32, '0');
			for (size_t i = 0; i < 16; i++) {
				result[i * 2] = digits[version[i] >> 4];
				result[i * 2 + 1] = digits[version[i] & 0x0F];
			}
			return result;
		};
		for (const auto &[id, machine] : this->_machines) {
			if (!machine.gameInProgress || !machine.host || !machine.players[0] || !machine.players[1])
				continue;
			const auto &room = machine.host->getRoomInfo();
			if ((room.ip.empty() || !room.port) && (room.ipv6.empty() || !room.port6))
				continue;
			auto guest = machine.players[0] == machine.host ? machine.players[1] : machine.players[0];
			auto candidates = nlohmann::json::array();
			bool spectatingAllowed = true;
			for (size_t seat = 0; seat < 2; ++seat) {
				const auto &report = machine.spectatorEndpoints[seat];
				if (!report.present) continue;
				spectatingAllowed = spectatingAllowed && report.allowed;
				if (!report.allowed) continue;
				const auto role = machine.players[seat] == machine.host ? "host" : "client";
				if (report.port) candidates.push_back({{"host", report.ipv4}, {"port", report.port}, {"role", role}});
				if (report.port6) candidates.push_back({{"host", report.ipv6}, {"port", report.port6}, {"role", role}});
			}
			snapshot["games"].push_back({
				{"lobby_name", this->_infos.name},
				{"spectator_candidates", candidates}, {"spectating_allowed", spectatingAllowed},
				{"machine", id}, {"generation", machine.matchGeneration},
				{"host", room.ip}, {"port", room.port},
				{"ipv6", room.ipv6}, {"port6", room.port6},
				{"host_ip", machine.host->getIp().toString()},
				{"client_ip", guest->getIp().toString()},
				{"host_uid", machine.host->getUniqueId()},
				{"client_uid", guest->getUniqueId()},
				{"game_id", versionHex(machine.host->getVersionString())},
				{"host_name", machine.host->getName()}, {"client_name", guest->getName()}
			});
		}
	}

	return snapshot.dump();
}

void Server::_publishSpectatorSnapshot()
{
	try {
		auto data = _state->invoke([&] { return _makeSpectatorSnapshot(); });
		if (data.size() > 60000)
			return;
		unsigned short controlPort = 18081;
		if (const char *setting = std::getenv("SOKU_SPECTATOR_CONTROL_PORT")) {
			char *end = nullptr;
			auto value = std::strtoul(setting, &end, 10);
			if (end != setting && *end == '\0' && value > 0 && value <= 65535)
				controlPort = static_cast<unsigned short>(value);
		}
		sf::UdpSocket socket;
		socket.send(data.data(), data.size(), sf::IpAddress::LocalHost, controlPort);
	} catch (const std::exception &e) {
		logLine(AsyncLog::Priority::Critical) << "Spectator snapshot failed: " << e.what() << std::endl;
	}
}

void Server::_updateAutoKickBattleStatus(Connection &connection, Lobbies::BattleStatus status)
{
	_state->requireOwner();

	uint64_t authorizedGeneration = 0;

	if (status == Lobbies::BATTLE_STATUS_PLAYING) {
		auto machineId = connection.getActiveMachine();

		if (machineId) {
			auto machineIt = this->_machines.find(*machineId);

			if (machineIt != this->_machines.end()) {
				auto &machine = machineIt->second;

				if (
					machine.gameInProgress &&
					(machine.players[0] == &connection || machine.players[1] == &connection)
				)
					authorizedGeneration = machine.matchGeneration;
			}
		}
	}
	connection.updateAutoKickBattleStatus(status, authorizedGeneration);
}

void Server::_receiveNetworkUdp(const std::vector<std::shared_ptr<Connection>> &clients)
{
	if (!_networkUdpBound) return;
	for (unsigned i=0;i<512;++i) {
		char bytes[128];
		size_t size=0;
		sf::IpAddress address;
		unsigned short port=0;
		const auto status=_networkUdp.receive(bytes,sizeof(bytes),size,address,port);
		if (status==sf::Socket::NotReady) break;
		if (status!=sf::Socket::Done || size<1+LobbyNetwork::TokenSize || size>LobbyNetwork::DatagramSize) continue;
		const std::string_view data(bytes,size);
		if (data.front()!='R' && data.front()!='E') continue;
		for (const auto &client:clients) {
			if (!client->networkCapable || client->networkUdpToken.empty() || client->getIp()!=address ||
				data.substr(1,LobbyNetwork::TokenSize)!=client->networkUdpToken) continue;
			if (data.front()=='R' && size==1+LobbyNetwork::TokenSize) {
				// Register only when seeking a UDP route; do not let repeated
				// registration replace an endpoint during a live probe.
				if (!client->networkUdpPort) client->networkUdpPort=port;
			} else if (data.front()=='E' && port==client->networkUdpPort &&
				client->networkProbeUdp && !client->networkNonce.empty() &&
				data.substr(1+LobbyNetwork::TokenSize)==client->networkNonce) {
				const auto elapsed=std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now()-client->networkProbeSent).count();
				client->networkQuality.add(static_cast<unsigned>((std::min)(elapsed,int64_t{3000})));
				client->networkNonce.clear();
				client->networkUdpMisses=0;
			}
			break;
		}
	}
}

void Server::_publishNetworkGrades(const std::vector<std::shared_ptr<Connection>> &clients,
	bool refresh, Connection *snapshot)
{
	std::string grades = "Q";
	auto flush = [&] {
		if (grades.size() == 1) return;
		const Lobbies::PacketMessage packet{LobbyNetwork::Channel, 0, grades};
		if (snapshot) {
			snapshot->send(&packet, sizeof(packet));
		} else {
			const auto payload = OutboundQueue::copy(&packet, sizeof(packet));
			for (const auto &client : clients)
				if (client->networkCapable) client->sendShared(payload);
		}
		grades = "Q";
	};
	for (const auto &client : clients) {
		const auto grade = client->networkDisplayGrade.shown;
		if (!client->networkCapable || !grade || (!refresh && !client->networkGradeDirty)) continue;
		const auto entry = " " + std::to_string(client->getId()) + ":" + std::to_string(grade);
		if (grades.size() + entry.size() > Lobbies::MAX_SHORT_MESSAGE_TEXT) flush();
		grades += entry;
		if (!snapshot) client->networkGradeDirty = false;
	}
	flush();
}

void Server::_updateNetworkQuality()
{
	using namespace std::chrono;
	const auto now=steady_clock::now();
	constexpr auto interval=seconds(1);
	const auto clients=_recipients();
	_receiveNetworkUdp(clients);
	for (const auto &client:clients) {
		if (!client->networkCapable || now<client->networkNextProbe) continue;
		client->networkNextProbe=now+interval;
		bool exhaustedUdpRetries = false;
		if (!client->networkNonce.empty()) {
			if (!client->networkProbeUdp) {
				client->networkQuality.add(3000);
			} else if (++client->networkUdpMisses >= LobbyNetwork::UdpAttempts) {
				client->networkUdpPort=0;
				client->networkUdpRetry=now+seconds(15);
				client->networkUdpMisses=0;
				exhaustedUdpRetries=true;
			}
		}
		if (!client->networkUdpToken.empty() && !client->networkUdpPort && now>=client->networkUdpRetry) {
			Lobbies::PacketMessage offer{LobbyNetwork::Channel,0,"U"+client->networkUdpToken};
			client->send(&offer,sizeof(offer));
			client->networkUdpRetry=now+seconds(5);
		}
		const bool useUdp=client->networkUdpPort!=0;
		if (useUdp!=client->networkProbeUdp) client->networkQuality={};
		client->networkProbeUdp=useUdp;
		client->networkNonce=std::to_string(now.time_since_epoch().count());
		client->networkProbeSent=steady_clock::now();
		Lobbies::PacketMessage ping{LobbyNetwork::Channel,0,"P"+client->networkNonce};
		if (useUdp) {
			const auto datagram="D"+client->networkUdpToken+client->networkNonce;
			_networkUdp.send(datagram.data(),datagram.size(),client->getIp(),client->networkUdpPort);
		} else
			client->send(&ping,sizeof(ping));
		// The next datagram uses a new nonce and timestamp, so a delayed reply
		// to an earlier attempt cannot inflate the RTT of a retry.
		const auto previousGrade=client->networkDisplayGrade.shown;
		const auto grade=exhaustedUdpRetries ? client->networkDisplayGrade.confirmTimeout() :
			client->networkQuality.fresh ?
				client->networkDisplayGrade.update(client->networkQuality.grade(),now,client->networkQuality.takeLatestGrade()) :
				client->networkDisplayGrade.shown;
		if (grade!=previousGrade) client->networkGradeDirty=true;
	}
	if (now >= _nextNetworkGradePublish) {
		_nextNetworkGradePublish = now + interval;
		// Existing clients expire a grade 15 seconds after its last update.
		const bool refresh = now >= _nextNetworkGradeRefresh;
		if (refresh) _nextNetworkGradeRefresh = now + seconds(10);
		_publishNetworkGrades(clients, refresh);
	}
}

void Server::_checkInactivePlayers()
{
	_state->requireOwner();
	const auto now = std::chrono::steady_clock::now();
	if (now - _lastAutoKickCheck < std::chrono::seconds(1)) return;
	_lastAutoKickCheck = now;
	if (!_autoKickEnabled) return;
	const auto timeout = _autoKickTimeout;
	std::unordered_set<uint64_t> battleSeats;
	battleSeats.reserve(_connections.size());
	for (const auto &[id, machine] : _machines) {
		(void)id;
		for (const auto &member : machine.players)
			if (auto player = member.lock()) battleSeats.insert(player->token());
	}
	// Decisions and activity/machine transitions run on the same owner, so no
	// stale enabled/timeout or membership snapshot can race the final kick.
	for (auto &connection : _connections) {
		if (!connection->isConnected() || !connection->isInit() || connection->isClosing()) continue;
		const bool occupiesBattleSeat = battleSeats.count(connection->token()) != 0;
		connection->setBattleSeatAutoKickExempt(occupiesBattleSeat,
			occupiesBattleSeat ? "battle-seat-repair" : "battle-seat-repair-cleared");
		if (connection->shouldAutoKick(timeout))
			connection->kick("Kicked for being inactive for " + std::to_string(timeout.count()) + " minutes.");
	}
}

bool Server::_onPlayerJoinArcade(Connection &connection, unsigned int aid, bool force)
{
	_state->requireOwner();
	sendDebug("Server::_onPlayerJoinArcade()");

	if (connection.getActiveMachine()) {
		if (!force) {
			return false;
		}
		this->_leaveArcade(connection);
	}

	connection.setNotPlaying();
	auto &machine = this->_machines[aid];
	auto referencePlayer = machine.players[0] ? machine.players[0] : machine.players[1];
	if (referencePlayer && !machine.gameInProgress && (!machine.players[0] || !machine.players[1])) {
		auto referenceBlocked = referencePlayer->blocksOpponent(
			connection.getName(), connection.getRealName(), connection.getIp().toString()
		);
		auto joiningBlocked = connection.blocksOpponent(
			referencePlayer->getName(), referencePlayer->getRealName(), referencePlayer->getIp().toString()
		);
		if (referenceBlocked || joiningBlocked) {
			std::string reason = "无法加入该对战机。\nUnable to join this arcade machine.";
			if (connection.supportsBlocklist())
				reason = referenceBlocked
					? "You have been blacklisted by this player."
					: "This player is in your blacklist.";
			Lobbies::PacketMessage blockedMessage{0xFF0000, 0, reason};
			Lobbies::PacketArcadeLeave leave{connection.getId()};
			connection.send(&blockedMessage, sizeof(blockedMessage));
			connection.send(&leave, sizeof(leave));
			connection.setNotPlaying();

			return true;
		}
	}

	if (referencePlayer && memcmp(referencePlayer->getVersionString(), connection.getVersionString(), 16) != 0) {
		bool foundVersion = false;
		std::string message = "Cannot join arcade " + std::to_string(aid) + " because the players here are using a different netplay version than you.\nYour version: ";

		for (unsigned i = 0; i < sizeof(versionNamesFull) / sizeof(*versionNamesFull); i++) {
			if (memcmp(versions[i * 2], connection.getVersionString(), 16) == 0) {
				message += std::string(versionNamesFull[i]) + " with SWR.";
				foundVersion = true;
				break;
			}
			if (memcmp(versions[i * 2 + 1], connection.getVersionString(), 16) == 0) {
				message += std::string(versionNamesFull[i]) + " without SWR.";
				foundVersion = true;
				break;
			}
		}
		if (!foundVersion)
			message += "Unknown version string.";
		foundVersion = false;
		message += "\nTheir version: ";
		for (unsigned i = 0; i < sizeof(versionNamesFull) / sizeof(*versionNamesFull); i++) {
			if (memcmp(versions[i * 2], referencePlayer->getVersionString(), 16) == 0) {
				message += std::string(versionNamesFull[i]) + " with SWR.";
				foundVersion = true;
				break;
			}
			if (memcmp(versions[i * 2 + 1], referencePlayer->getVersionString(), 16) == 0) {
				message += std::string(versionNamesFull[i]) + " without SWR.";
				foundVersion = true;
				break;
			}
		}
		if (!foundVersion)
			message += "Unknown version string.";

		Lobbies::PacketMessage errPacket{0xFF0000, 0, message};
		Lobbies::PacketArcadeLeave leave{connection.getId()};

		connection.send(&errPacket, sizeof(errPacket));
		connection.send(&leave, sizeof(leave));

		return false;
	}

	if (referencePlayer) {
		auto mySoku2 = connection.getSoku2Version();
		auto theirSoku2 = referencePlayer->getSoku2Version();
		bool bothPlayersUseTheirVersion = machine.players[0] && machine.players[1] &&
			machine.players[1]->getSoku2Version().major == theirSoku2.major &&
			machine.players[1]->getSoku2Version().minor == theirSoku2.minor &&
			machine.players[1]->getSoku2Version().letter == theirSoku2.letter;

		if (
			(theirSoku2.major || theirSoku2.minor) &&
			(theirSoku2.forceSoku2 || bothPlayersUseTheirVersion) &&
			(theirSoku2.major != mySoku2.major || theirSoku2.minor != mySoku2.minor || theirSoku2.letter != mySoku2.letter)
		) {
			std::string message = "Cannot join arcade " + std::to_string(aid) + " because your Soku2 version mismatches.\nYour version: ";

			if (mySoku2.major || mySoku2.minor) {
				message += std::to_string(mySoku2.major) + "." + std::to_string(mySoku2.minor);
				if (mySoku2.letter)
					message += std::string(&mySoku2.letter, 1);
			} else
				message += "Not found.";
			message += "\nTheir version: ";
			message += std::to_string(theirSoku2.major) + "." + std::to_string(theirSoku2.minor);
			if (theirSoku2.letter)
				message += std::string(&theirSoku2.letter, 1);

			Lobbies::PacketMessage errPacket{0xFF0000, 0, message};
			Lobbies::PacketArcadeLeave leave{connection.getId()};

			connection.send(&errPacket, sizeof(errPacket));
			connection.send(&leave, sizeof(leave));

			return false;
		}
	}

	Lobbies::PacketMessage msgPacket{0x00FFFF, 0, "You joined arcade " + std::to_string(aid) + "."};
	Lobbies::PacketArcadeEngage engage{connection.getId(), aid};
	bool gameInProgress = machine.gameInProgress;
	int openBattleSeat = !machine.players[0] ? 0 : (!machine.players[1] ? 1 : -1);
	bool spectator = gameInProgress || openBattleSeat < 0;

	if (!spectator) {
		machine.players[openBattleSeat] = &connection;
		if (machine.players[0] && machine.players[1] && !this->_startRoom(machine, connection)) {
			sendDebug("this->_startRoom(machine) failed.");
			machine.players[openBattleSeat] = nullptr;
			return true;
		}
	}

	// Commit the seat only once room setup has accepted the player.
	connection.setActiveMachine(aid);
	connection.clearAutoKickMatch("arcade-entry", false);
	connection.setBattleSeatAutoKickExempt(!spectator, spectator ? "spectator-entry" : "battle-seat-entry");
	connection.send(&msgPacket, sizeof(msgPacket));
	if (spectator) {
		machine.spectators.push_back(&connection);

		if (gameInProgress && machine.host) {
			Lobbies::PacketGameStart packet{machine.host->getRoomInfo().ip, machine.host->getRoomInfo().port, machine.host->getRoomInfo().ipv6, machine.host->getRoomInfo().port6, true};

			connection.send(&packet, sizeof(packet));
		}
	}
	sendDebug("Machine size " + std::to_string((machine.players[0] != nullptr) + (machine.players[1] != nullptr) + machine.spectators.size()) + ".");

	this->_broadcast(&engage, sizeof(engage));
	return true;
}

void Server::_leaveArcade(Connection &connection, bool connectionLost)
{
	_state->requireOwner();
	sendDebug("Server::_leaveArcade()");
	auto machineId = connection.getActiveMachine();

	if (!machineId) {
		if (!connectionLost)
			connection.clearAutoKickMatch("arcade-leave", connection.getAutoKickSnapshot().matchGeneration != 0);
		return;
	}
	auto machineIt = this->_machines.find(*machineId);
	if (machineIt == this->_machines.end()) {
		connection.setBattleSeatAutoKickExempt(false, "missing-machine-leave");
		if (!connectionLost)
			connection.clearAutoKickMatch("missing-machine-leave", true);
		connection.setNotPlaying();
		return;
	}
	auto &machine = machineIt->second;
	bool battleSeat = machine.players[0] == &connection || machine.players[1] == &connection;

	if (machine.gameInProgress && battleSeat) {
		// This is one of the players, so we boot everyone out
		std::vector<Connection *> members;

		for (auto player : machine.players)
			if (player)
				members.push_back(player.lock().get());
		for (auto spectator : machine.spectators)
			if (auto c = spectator.lock()) members.push_back(c.get());
		for (auto *c1 : members) {
			Lobbies::PacketArcadeLeave packet{c1->getId()};
			bool detachedBattlePlayer = connectionLost && c1 != &connection &&
				(c1 == machine.players[0] || c1 == machine.players[1]) && c1->isConnected() && c1->isInit();

			this->_broadcast(&packet, sizeof(packet), OutboundQueue::Traffic::Control, 0,
				connection.getId(), detachedBattlePlayer ? c1 : nullptr);
			c1->setNotPlaying();
			c1->setBattleSeatAutoKickExempt(false, "battle-seat-leave");
			if (detachedBattlePlayer)
				c1->detachAutoKickMatch("peer-lobby-disconnected");
			else
				c1->clearAutoKickMatch("arcade-closed", c1 == machine.players[0] || c1 == machine.players[1]);
		}
		machine.players = {};
		machine.spectators.clear();
		machine.gameInProgress = false;
		machine.host = nullptr;
		machine.matchGeneration = 0;
	} else {
		for (auto &player : machine.players)
			if (player == &connection)
				player = nullptr;
		auto spectator = std::find(machine.spectators.begin(), machine.spectators.end(), &connection);

		if (spectator != machine.spectators.end())
			machine.spectators.erase(spectator);
		connection.setBattleSeatAutoKickExempt(false, battleSeat ? "battle-seat-leave" : "spectator-leave");
		connection.clearAutoKickMatch(battleSeat ? "battle-seat-leave" : "spectator-leave", battleSeat);
		connection.setNotPlaying();
	}
}

std::vector<std::string> Server::_parseCommand(const std::string &msg)
{
	std::string token;
	std::vector<std::string> result;
	//bool q = false;
	//bool sq = false;
	bool esc = false;

	for (auto c : msg) {
		if (esc) {
			token += c;
			esc = false;
		} else if (c == '\\')
			esc = true;
		/*else if (c == '"' && !sq)
			q = !q;
		else if (c == '\'' && !q)
			sq = !sq;*/
		else if (!isspace(static_cast<unsigned char>(c))/* || q || sq*/)
			token += c;
		else {
			result.push_back(token);
			token.clear();
		}
	}
	result.push_back(token);
	return result;
}

Connection *Server::_findPlayer(uint32_t id)
{
	_state->requireOwner();

	for (auto &c : this->_connections)
		if (c->getId() == id) {
			if (c->isInit())
				return &*c;
			return nullptr;
		}

	return nullptr;
}

Connection *Server::_findPlayer(const std::string &name)
{
	_state->requireOwner();
	if (name.empty())
		return nullptr;
	if (name[0] != '@')
		return this->_findPlayer(std::stoul(name));

	for (auto &c : this->_connections)
		if ('@' + c->getName() == name) {
			if (c->isInit())
				return &*c;
			return nullptr;
		}

	return nullptr;
}

const std::map<std::string, Server::Cmd> Server::_commands{
	{"help",    {"[command]", "Displays all commands or detailed help for one command.\nExample:\n/help\n/help join", &Server::_helpCmd}},
	{"join",    {"<player>", "Joins the arcade machine used by a player. Use a player id or exact @name. Updated clients support Tab and Up/Down player completion.\nExample:\n/join 1\n/join @PinkySmile", &Server::_joinCmd}},
	{"list",    {"", "Displays the ids and names of all connected players.\nExample:\n/list", &Server::_listCmd}},
	{"msg",     {"<player> <message>", "Sends a private message. Use a player id or exact @name. Updated clients support fuzzy name search with Tab and Up/Down completion.\nExample:\n/msg 1 Hello!\n/msg @PinkySmile Hello!", &Server::_msgCmd}},
	{"report",  {"[player] <reason>", "Privately reports an incident to the server operators. If the player is online, optionally specify a player id or exact @name; otherwise enter the reason directly. Updated clients support fuzzy player completion. After reporting, send supporting evidence in QQ group 178884533 or privately message an administrator from the group.\nExample:\n/report @PinkySmile Repeated harassment\n/report The reported player has already left the lobby", &Server::_reportCmd}},
};

const std::map<std::string, Server::Cmd> Server::_adminCommands{
	{"fireworks", {"start <hours>h | start [delay=2] [duration=480] | stop | status", "Controls rooftop fireworks for this lobby.", &Server::_fireworksCmd}},
	{"ban",    {"<player> <reason>", "Bans a player by id or exact @name.\nExample:\n/ban @PinkySmile Repeated abuse\n/ban 1 Repeated abuse", &Server::_banCmd}},
	{"banip",  {"<ip> <reason>", "Bans an IP address.\nExample:\n/banip 192.0.2.1 Repeated abuse", &Server::_banipCmd}},
	{"kick",   {"<player> <reason>", "Kicks a player by id or exact @name.\nExample:\n/kick @PinkySmile Please reconnect\n/kick 1 Please reconnect", &Server::_kickCmd}},
	{"say",    {"<message>", "Sends a message as the server.\nExample:\n/say Hello!", &Server::_sayCmd}},
	{"warn",   {"<message>", "Sends an important message to everyone.\nExample:\n/warn The server will close in 5 minutes.", &Server::_warnCmd}},
	{"startautokick", {"<minutes>", "Starts automatic kicking of inactive players.\nExample:\n/startautokick 30", &Server::_startAutoKickCmd}},
	{"stopautokick",  {"", "Stops automatic kicking of inactive players.", &Server::_stopAutoKickCmd}},
	{"checkautokick", {"[player]", "Displays detailed automatic kick state for all players or one player.", &Server::_checkAutoKickCmd}},
	{"checkconnections", {"[player]", "Displays connection queues, traffic, handler latency and rate-limit counters. Use an id or exact @name.", &Server::_checkConnectionsCmd}},
};

void Server::sendSystemMessageTo(Connection *recipient, const std::string &msg, unsigned color)
{
	if (recipient) {
		Lobbies::PacketMessage m{static_cast<int>(color), 0, msg};

		recipient->send(&m, sizeof(m));
	} else
		logLine(AsyncLog::Priority::Critical) << msg << std::endl;
}

void Server::_helpCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (!args.empty()) {
		auto it = Server::_commands.find(args[0]);

		if (it != Server::_commands.end())
			return sendSystemMessageTo(author, "/" + it->first + " " + it->second.usage + ": " + it->second.description, 0xFFFF00);
		if (!author || author->getIp() == sf::IpAddress::LocalHost) {
			auto ita = Server::_adminCommands.find(args[0]);

			if (ita != Server::_adminCommands.end())
				return sendSystemMessageTo(author, "/" + ita->first + " " + ita->second.usage + ": " + ita->second.description, 0xFFFF00);
		}
		return sendSystemMessageTo(author, "未知指令：" + args[0] + "。\nUnknown command \"" + args[0] + "\".", 0xFF0000);
	}

	std::string msg;

	msg += "Available commands:";
	for (auto &cmd : Server::_commands) {
		auto tmp = "/" + cmd.first + " " + cmd.second.usage;

		if (msg.size() + tmp.size() < sizeof(Lobbies::PacketMessage::message))
			msg += "\n" + tmp;
		else {
			sendSystemMessageTo(author, msg, 0xFFFF00);
			msg = tmp;
		}
	}
	if (!author || author->getIp() == sf::IpAddress::LocalHost)
		for (auto &cmd : Server::_adminCommands) {
			auto tmp = "/" + cmd.first + " " + cmd.second.usage;

			if (msg.size() + tmp.size() < sizeof(Lobbies::PacketMessage::message))
				msg += "\n" + tmp;
			else {
				sendSystemMessageTo(author, msg, 0xFFFF00);
				msg = tmp;
			}
		}
	sendSystemMessageTo(author, msg, 0xFFFF00);
}

void Server::_joinCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (args.empty())
		return sendSystemMessageTo(author, "缺少玩家参数，请使用 /help join 查看帮助。\nMissing player argument. Use /help join for more information.", 0xFF0000);
	if (!author)
		return sendSystemMessageTo(author, "只能在大厅内使用。\nCan only be used in a lobby.", 0xFF0000);

	const auto &name = args.front();
	Connection *player;

	try {
		player = this->_findPlayer(name);
	} catch (std::exception &e) {
		sendSystemMessageTo(author, name + " 不是有效的玩家 ID，是否要改用 @" + name + "？\n" + name + " is not a valid player id. Did you want to use @" + name + " instead?", 0xFF0000);
		return;
	}

	if (!player)
		sendSystemMessageTo(author, "找不到玩家 " + name + "。\nCannot find player " + name + ".", 0xFF0000);
	else if (!player->getActiveMachine())
		sendSystemMessageTo(author, name + " 当前不在对战机或观战机。\n" + name + " is not at an arcade machine.", 0xFF0000);
	else
		this->_onPlayerJoinArcade(*author, *player->getActiveMachine());
}

void Server::_listCmd(Connection *author, const std::vector<std::string> &)
{
	_state->requireOwner();

	std::vector<Connection *> players;

	for (auto &c : this->_connections)
		if (c->isInit())
			players.push_back(&*c);
	std::sort(players.begin(), players.end(), [](Connection *a, Connection *b){
		return a->getId() < b->getId();
	});

	std::string msg = "There are " + std::to_string(players.size()) + " players connected.";

	for (auto &c : players)
		msg += "\n" + std::to_string(c->getId()) + ": " + c->getName();

	sendSystemMessageTo(author, msg, 0xFFFF00);
}

void Server::_teleportCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (!author)
		return sendSystemMessageTo(author, "只能在大厅内使用。\nCan only be used in a lobby.", 0xFF0000);
	if (args.empty())
		return sendSystemMessageTo(author, "缺少玩家参数，请使用 /help teleport 查看帮助。\nMissing player argument. Use /help teleport for more information.", 0xFF0000);

	auto name = args.front();
	Connection *player;

	try {
		player = this->_findPlayer(name);
	} catch (std::exception &e) {
		sendSystemMessageTo(author, name + " 不是有效的玩家 ID，是否要改用 @" + name + "？\n" + name + " is not a valid player id. Did you want to use @" + name + " instead?", 0xFF0000);
		return;
	}

	if (!player)
		return sendSystemMessageTo(author, "找不到玩家 " + name + "。\nCannot find player " + name + ".", 0xFF0000);

	Lobbies::PacketPosition pos{author->getId(), player->getPos().x, player->getPos().y, player->getDir(), player->getBattleStatus()};

	sendSystemMessageTo(author, "Teleporting to " + player->getName() + " at x:" + std::to_string(player->getPos().x) + " y:" + std::to_string(player->getPos().y) + ".", 0xFFFF00);
	author->send(&pos, sizeof(pos));
	author->send(&pos, sizeof(pos));
	author->send(&pos, sizeof(pos));
	author->send(&pos, sizeof(pos));
}

void Server::_msgCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (!author)
		return sendSystemMessageTo(author, "只能在大厅内使用。\nCan only be used in a lobby.", 0xFF0000);
	if (args.empty())
		return sendSystemMessageTo(author, "缺少玩家参数，请使用 /help msg 查看帮助。\nMissing player argument. Use /help msg for more information.", 0xFF0000);

	auto name = args.front();
	auto msg = join(args.begin() + 1, args.end(), ' ');
	Connection *player;

	try {
		player = this->_findPlayer(name);
	} catch (std::exception &e) {
		sendSystemMessageTo(author, name + " 不是有效的玩家 ID，是否要改用 @" + name + "？\n" + name + " is not a valid player id. Did you want to use @" + name + " instead?", 0xFF0000);
		return;
	}

	if (!player)
		return sendSystemMessageTo(author, "找不到玩家 " + name + "。\nCannot find player " + name + ".", 0xFF0000);

	auto realMessage1 = "[from " + (author ? author->getName() : std::string("*CONSOLE*")) + "]: " + msg;
	auto realMessage2 = "[to " + player->getName() + "]: " + msg;

	for (char &i : realMessage1) {
		if (i == '<')
			i = '{';
		if (i == '>')
			i = '}';
	}
	for (char &i : realMessage2) {
		if (i == '<')
			i = '{';
		if (i == '>')
			i = '}';
	}

	Lobbies::PacketMessage msgPacket1{-1, author ? author->getId() : 0, realMessage1};
	Lobbies::PacketMessage msgPacket2{-1, author ? author->getId() : 0, realMessage2};

	logLine() << '[' << escapeLogField(author ? author->getName() : "*CONSOLE*") << " -> " << escapeLogField(player->getName()) << "]: " << escapeLogField(msg) << std::endl;
	if (author)
		author->sendShared(OutboundQueue::copy(&msgPacket2, sizeof(msgPacket2)), OutboundQueue::Traffic::Chat);
	for (auto &word : this->_bannedWords) {
		auto pos = msg.find(word);

		if (pos == std::string::npos)
			continue;
		if (pos != 0 && isalpha(static_cast<unsigned char>(msg[pos - 1])))
			continue;
		if (pos != msg.size() - word.size() && isalpha(static_cast<unsigned char>(msg[pos + word.size()])))
			continue;
		logLine() << "Private message from " << escapeLogField(author ? author->getName() : "*CONSOLE*") << " to " << escapeLogField(player->getName()) << " has been shadow banned (" << escapeLogField(msg.substr(pos, word.size())) << ")" << std::endl;
		return;
	}
	player->sendShared(OutboundQueue::copy(&msgPacket1, sizeof(msgPacket1)), OutboundQueue::Traffic::Chat);
}

void Server::_reportCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (!author)
		return sendSystemMessageTo(author, "只能在大厅内使用。\nCan only be used in a lobby.", 0xFF0000);
	if (args.empty())
		return sendSystemMessageTo(author, "缺少举报原因，请使用 /help report 查看帮助。\nMissing report reason. Use /help report for more information.", 0xFF0000);

	auto hasExplicitPlayer = !args[0].empty() && (args[0].front() == '@' || std::all_of(args[0].begin(), args[0].end(), [](unsigned char chr) {
		return std::isdigit(chr);
	}));
	Connection *player = nullptr;
	std::string reason;
	if (hasExplicitPlayer) {
		if (args.size() < 2)
			return sendSystemMessageTo(author, "缺少举报原因，请使用 /help report 查看帮助。\nMissing report reason. Use /help report for more information.", 0xFF0000);
		try {
			player = this->_findPlayer(args[0]);
		} catch (std::exception &) {
			return sendSystemMessageTo(author, args[0] + " 不是有效的玩家 ID。\n" + args[0] + " is not a valid player id.", 0xFF0000);
		}
		if (!player)
			return sendSystemMessageTo(
				author,
				"找不到 " + args[0] + "。如举报已离开大厅的玩家，请省略玩家并直接输入原因。\nCannot find " + args[0] + ". To report a player who has left, omit the player and enter the reason directly.",
				0xFF0000
			);
		if (player == author)
			return sendSystemMessageTo(author, "不能举报自己。\nYou cannot report yourself.", 0xFF0000);
		reason = join(args.begin() + 1, args.end(), ' ');
	} else
		reason = join(args.begin(), args.end(), ' ');
	if (reason.find_first_not_of(" \t\r\n") == std::string::npos)
		return sendSystemMessageTo(author, "缺少举报原因，请使用 /help report 查看帮助。\nMissing report reason. Use /help report for more information.", 0xFF0000);
	if (!serverLog().push("[REPORT] " + escapeLogField(author->getName()) + " reported " +
		escapeLogField(player ? player->getName() : "<unspecified player>") + ": " + escapeLogField(reason), AsyncLog::Priority::Critical))
		return sendSystemMessageTo(author, "举报日志暂时繁忙，本次未记录，请稍候重试。\nReport logging is busy; this report was not recorded. Please try again later.", 0xFF0000);
	sendSystemMessageTo(
		author,
		"举报已记录。请将证据发到群178884533，或私聊群管理员。\n"
		"如举报在线玩家可：/report @玩家 原因\n"
		"如举报玩家不在大厅内可：/report 原因\n"
		"无意义举报请重新提交并在原因中说明，否则可能导致封禁。",
		0x00FFFF
	);
}

void Server::_banCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (args.empty())
		return sendSystemMessageTo(author, "缺少玩家参数，请使用 /help ban 查看帮助。\nMissing player argument. Use /help ban for more information.", 0xFF0000);

	auto reason = args.size() == 1 ? "Banned by an operator" : join(args.begin() + 1, args.end(), ' ');
	Connection *player;

	try {
		player = this->_findPlayer(args[0]);
	} catch (std::exception &e) {
		sendSystemMessageTo(author, args[0] + " 不是有效的玩家 ID，是否要改用 @" + args[0] + "？\n" + args[0] + " is not a valid player id. Did you want to use @" + args[0] + " instead?", 0xFF0000);
		return;
	}

	if (!player)
		return sendSystemMessageTo(author, "找不到玩家 " + args[0] + "。\nCannot find player " + args[0] + ".", 0xFF0000);
	this->_banList.emplace_back();

	auto &entry = this->_banList.back();

	memset(&entry, 0, sizeof(entry));
	sendSystemMessageTo(author, "Banned " + player->getName(), 0xFFFF00);
	strncpy(entry.ip, player->getIp().toString().c_str(), sizeof(entry.ip));
	strncpy(entry.profileName, player->getRealName().c_str(), sizeof(entry.profileName));
	strncpy(entry.reason, reason.c_str(), sizeof(entry.reason));
	player->kick(reason);
}

void Server::_banipCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (args.empty())
		return sendSystemMessageTo(author, "缺少 IP 参数，请使用 /help banip 查看帮助。\nMissing IP argument. Use /help banip for more information.", 0xFF0000);

	// SFML's string constructor may resolve a hostname synchronously. This is an
	// IP command; parse numeric IPv4 here so an admin typo cannot stall the owner.
	std::array<sf::Uint8, 4> octets{};
	size_t offset = 0;
	const auto &address = args.front();
	for (size_t i = 0; i < octets.size(); ++i) {
		unsigned value = 0, digits = 0;
		while (offset < address.size() && address[offset] >= '0' && address[offset] <= '9') {
			value = value * 10 + address[offset++] - '0';
			if (++digits > 3 || value > 255) break;
		}
		if (!digits || digits > 3 || value > 255 ||
			(i < 3 ? offset == address.size() || address[offset++] != '.' : offset != address.size()))
			return sendSystemMessageTo(author, "提供的 IP 地址无效。\nInvalid IP address provided.", 0xFF0000);
		octets[i] = static_cast<sf::Uint8>(value);
	}
	auto ip = sf::IpAddress(octets[0], octets[1], octets[2], octets[3]);
	auto reason = args.size() == 1 ? "Banned by an operator" : join(args.begin() + 1, args.end(), ' ');
	std::string name;

	if (ip == sf::IpAddress::None)
		return sendSystemMessageTo(author, "提供的 IP 地址无效。\nInvalid IP address provided.", 0xFF0000);

	auto it = std::find_if(this->_banList.begin(), this->_banList.end(), [ip](BanEntry &entry){
		return ip.toString() == entry.ip;
	});

	if (it == this->_banList.end()) {
		this->_banList.emplace_back();
		auto &entry = this->_banList.back();
		sendSystemMessageTo(author, "Banned " + ip.toString(), 0xFFFF00);
		memset(&entry, 0, sizeof(entry));
		strncpy(entry.ip, ip.toString().c_str(), sizeof(entry.ip));
		strncpy(entry.profileName, ip.toString().c_str(), sizeof(entry.profileName));
		strncpy(entry.reason, reason.c_str(), sizeof(entry.reason));
	} else {
		sendSystemMessageTo(author, "Updated entry for " + std::string(it->profileName), 0xFFFF00);
		strncpy(it->reason, reason.c_str(), sizeof(it->reason));
	}

	std::vector<Connection *> toKick;

	for (auto &c : this->_connections)
		if (c->getIp() == ip && c->isInit())
			toKick.push_back(&*c);

	for (auto c : toKick)
		c->kick(reason);
}

void Server::_kickCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (args.empty())
		return sendSystemMessageTo(author, "缺少玩家参数，请使用 /help kick 查看帮助。\nMissing player argument. Use /help kick for more information.", 0xFF0000);

	auto reason = args.size() == 1 ? "Kicked by an operator" : join(args.begin() + 1, args.end(), ' ');
	Connection *player;

	try {
		player = this->_findPlayer(args[0]);
	} catch (std::exception &e) {
		sendSystemMessageTo(author, args[0] + " 不是有效的玩家 ID，是否要改用 @" + args[0] + "？\n" + args[0] + " is not a valid player id. Did you want to use @" + args[0] + " instead?", 0xFF0000);
		return;
	}

	if (!player)
		return sendSystemMessageTo(author, "找不到玩家 " + args[0] + "。\nCannot find player " + args[0] + ".", 0xFF0000);
	player->kick(reason);
}

void Server::_sayCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	auto realMessage = "[*CONSOLE*]: " + join(args.begin(), args.end(), ' ');

	for (char &i : realMessage) {
		if (i == '<')
			i = '{';
		if (i == '>')
			i = '}';
	}

	Lobbies::PacketMessage msgPacket{-1, 0, realMessage};

	logLine() << realMessage << std::endl;
	for (auto &word : this->_bannedWords) {
		auto pos = realMessage.find(word);

		if (pos == std::string::npos)
			continue;
		if (pos != 0 && isalpha(realMessage[pos - 1]))
			continue;
		if (pos != realMessage.size() - word.size() && isalpha(realMessage[pos + word.size()]))
			continue;
		logLine() << "Message from " << escapeLogField(author ? author->getName() : "*CONSOLE*") << " has been shadow banned (" << escapeLogField(realMessage.substr(pos, word.size())) << ")" << std::endl;
		if (author)
			author->send(&msgPacket, sizeof(msgPacket));
		return;
	}

	this->_broadcast(&msgPacket, sizeof(msgPacket));
}

void Server::_warnCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	auto realMessage = join(args.begin(), args.end(), ' ');

	for (char &i : realMessage) {
		if (i == '<')
			i = '{';
		if (i == '>')
			i = '}';
	}

	Lobbies::PacketMessage msgPacket{0xFFFF00, 0, realMessage};
	Lobbies::PacketImportantMessage msgPacket2{realMessage};

	logLine() << realMessage << std::endl;
	const auto message = OutboundQueue::copy(&msgPacket, sizeof(msgPacket));
	const auto important = OutboundQueue::copy(&msgPacket2, sizeof(msgPacket2));

	for (const auto &c : this->_recipients()) { c->sendShared(message); c->sendShared(important); }
}

void Server::_startAutoKickCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (args.size() != 1 || args[0].empty())
		return sendSystemMessageTo(author, "用法：/startautokick <分钟>\nUsage: /startautokick <minutes>", 0xFF0000);

	unsigned long long minutes;
	size_t parsed = 0;

	try {
		if (!std::all_of(args[0].begin(), args[0].end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
			throw std::invalid_argument("minutes");
		minutes = std::stoull(args[0], &parsed);
	} catch (const std::exception &) {
		return sendSystemMessageTo(author, "不活跃时间必须为正整数分钟。\nThe inactivity time must be a positive whole number of minutes.", 0xFF0000);
	}
	if (
		parsed != args[0].size() ||
		minutes == 0 ||
		minutes > static_cast<unsigned long long>(std::chrono::duration_cast<std::chrono::minutes>(std::chrono::steady_clock::duration::max()).count())
	)
		return sendSystemMessageTo(author, "不活跃时间必须为正整数分钟。\nThe inactivity time must be a positive whole number of minutes.", 0xFF0000);

	{
		for (auto &connection : this->_connections)
			if (connection->isInit())
				connection->markActive("autokick-started");
		this->_autoKickTimeout = std::chrono::minutes(minutes);
		this->_autoKickEnabled = true;
	}

	sendSystemMessageTo(author, "Automatic inactive-player kicking started with a " + std::to_string(minutes) + " minute timeout.", 0xFFFF00);
}

void Server::_stopAutoKickCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (!args.empty())
		return sendSystemMessageTo(author, "用法：/stopautokick\nUsage: /stopautokick", 0xFF0000);

	{
		this->_autoKickEnabled = false;
	}
	sendSystemMessageTo(author, "Automatic inactive-player kicking stopped.", 0xFFFF00);
}

void Server::_checkConnectionsCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (args.size() > 1 || (!args.empty() && args[0].empty()))
		return sendSystemMessageTo(author, "Usage: /checkconnections [id|@name]", 0xFF0000);
	std::optional<uint32_t> filterId;
	if (!args.empty() && args[0].front() != '@') {
		try {
			size_t parsed = 0;
			auto value = std::stoull(args[0], &parsed);
			if (parsed != args[0].size() || value > std::numeric_limits<uint32_t>::max() ||
				!std::all_of(args[0].begin(), args[0].end(), [](unsigned char c) { return c >= '0' && c <= '9'; }))
				throw std::invalid_argument("id");
			filterId = static_cast<uint32_t>(value);
		} catch (const std::exception &) {
			return sendSystemMessageTo(author, "Player must be an id or an exact @name.", 0xFF0000);
		}
	}
	struct Row { std::shared_ptr<Connection> connection; std::string name; bool initialized; };
	std::vector<Row> connections;
	{
		// Identity and membership are read on their owner, including list-only sessions.

		for (const auto &connection : this->_connections) {
			if (!connection->isConnected()) continue;
			if (filterId && connection->getId() != *filterId) continue;
			auto name = connection->getName();
			if (!args.empty() && !filterId && "@" + name != args[0]) continue;
			connections.push_back({connection, std::move(name), connection->isInit()});
		}
	}
	// Snapshots run on the owner; output only enqueues. Counters last for this TCP connection.
	sendSystemMessageTo(author, "Connections=" + std::to_string(connections.size()) +
		" | chat+private=2/s burst=6 commands=2/s burst=6 reports=1/10s burst=2"
		" | counts=accepted/dropped (TCP lifetime)", 0xFFFF00);
	FanoutBudget::Stats fanout;
	{
		fanout = this->_fanoutBudget.stats();
	}
	const auto logs = serverLog().stats();
	const auto owner = _state->stats();
#ifdef __linux__
	const auto network = _network->stats();
	sendSystemMessageTo(author, "Network=epoll threads=1 active=" + std::to_string(network.active) +
		" waits=" + std::to_string(network.waits) + " events=" + std::to_string(network.events) +
		" steps=" + std::to_string(network.steps) + " signals=" + std::to_string(network.signals), 0xFFFF00);
#endif
	sendSystemMessageTo(author, "State pending=" + std::to_string(owner.pending) + " bytes=" + std::to_string(owner.bytes) +
		" peak=" + std::to_string(owner.peak) + " completed=" + std::to_string(owner.completed) +
		" backpressure=" + std::to_string(owner.backpressure) + " failures=" + std::to_string(owner.failures) +
		" oldestMs=" + std::to_string(owner.oldest.count()) + " maxWaitMs=" + std::to_string(owner.maxWait.count()) +
		" maxHandlerMs=" + std::to_string(owner.maxHandler.count()), 0xFFFF00);
	sendSystemMessageTo(author, "Fanout bytes=" + std::to_string(fanout.bytes) + " accepted=" + std::to_string(fanout.accepted) +
		" dropped=" + std::to_string(fanout.dropped) + " quietReserve=" + std::to_string(fanout.quietReserve) +
		" | logQueued=" + std::to_string(logs.queuedBytes) + " logInFlight=" + std::to_string(logs.inFlightBytes) +
		" logDroppedNormal=" + std::to_string(logs.droppedNormal) + " logDroppedCritical=" + std::to_string(logs.droppedCritical) +
		" logSinkFailures=" + std::to_string(logs.sinkFailures), 0xFFFF00);
	for (const auto &row : connections) {
		const auto &connection = row.connection;
		const auto state = connection->getNetworkSnapshot();
		auto name = row.name;
		for (auto &c : name)
			if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F) c = '?';
		if (name.size() > 64) name.resize(64);
		std::string line = "#" + std::to_string(connection->getId()) + " " + name +
			" token=" + std::to_string(state.token) + " session=" + std::to_string(state.session) +
			" stateApplied=" + std::to_string(state.stateApplied) + " stale=" + std::to_string(state.stateStale) +
			" ingressPauses=" + std::to_string(state.ingressPauses) +
			" init=" + (row.initialized ? "yes" : "no") +
			" closing=" + (state.closing ? "yes" : "no") +
			" | rxIdle=" + std::to_string(state.receiveIdle.count()) + "s" +
			" rxBytes=" + std::to_string(state.receivedBytes) +
			" txBytes=" + std::to_string(state.sentBytes) +
			" rxPackets=" + std::to_string(state.receivedPackets) +
			" handlerMaxUs=" + std::to_string(state.maxHandlerTime.count()) +
			" | queued=" + std::to_string(state.queuedBytes) +
			" peak=" + std::to_string(state.peakQueuedBytes) +
			" frames=" + std::to_string(state.queuedFrames) +
			" oldestMs=" + std::to_string(state.oldestQueuedFor.count()) +
			" stall=" + std::to_string(state.sendStall.count()) + "s" +
			" shedChat=" + std::to_string(state.shedChat) + " shedPosition=" + std::to_string(state.shedPosition) +
			" coalesced=" + std::to_string(state.coalescedPosition) + " fanoutDropped=" + std::to_string(state.fanoutDropped) +
			" rxSlices=" + std::to_string(state.receiveSlices) + " |";
		line += " controlDropped=" + std::to_string(state.controlDropped);
		for (size_t i = 0; i < MessageAdmission::KIND_COUNT; ++i)
			line += " " + std::string(MessageAdmission::name(static_cast<MessageAdmission::Kind>(i))) + "=" +
				std::to_string(state.messages.accepted[i]) + "/" + std::to_string(state.messages.dropped[i]);
		if (state.closing) line += " cause=" + (state.transportFailure.empty() ? state.closeReason : state.transportFailure);
		sendSystemMessageTo(author, line, 0xFFFF00);
	}
}

void Server::_checkAutoKickCmd(Connection *author, const std::vector<std::string> &args)
{
	_state->requireOwner();
	if (args.size() > 1 || (!args.empty() && args[0].empty()))
		return sendSystemMessageTo(author, "用法：/checkautokick [玩家]\nUsage: /checkautokick [player]", 0xFF0000);

	bool enabled;
	std::chrono::minutes timeout{0};
	{
		enabled = this->_autoKickEnabled;
		timeout = this->_autoKickTimeout;
	}

	std::vector<std::shared_ptr<Connection>> connections;
	{
		for (auto &connection : this->_connections)
			if (connection->isConnected() && connection->isInit())
				connections.push_back(connection);
	}

	if (!args.empty()) {
		std::vector<std::shared_ptr<Connection>> filtered;
		const auto &filter = args[0];

		if (filter.front() == '@') {
			for (auto &connection : connections)
				if ("@" + connection->getName() == filter)
					filtered.push_back(connection);
		} else {
			size_t parsed = 0;
			unsigned long id;

			try {
				id = std::stoul(filter, &parsed);
			} catch (const std::exception &) {
				return sendSystemMessageTo(author, "玩家必须使用数字 ID 或准确的 @名称。\nPlayer must be an id or an exact @name.", 0xFF0000);
			}
			if (parsed != filter.size())
				return sendSystemMessageTo(author, "玩家必须使用数字 ID 或准确的 @名称。\nPlayer must be an id or an exact @name.", 0xFF0000);
			for (auto &connection : connections)
				if (connection->getId() == id)
					filtered.push_back(connection);
		}
		if (filtered.empty())
			return sendSystemMessageTo(author, "没有在线玩家匹配 " + filter + "。\nNo connected player matches " + filter + ".", 0xFF0000);
		connections = std::move(filtered);
	}

	auto statusName = [](Lobbies::BattleStatus status) {
		switch (status) {
		case Lobbies::BATTLE_STATUS_IDLE:
			return "IDLE";
		case Lobbies::BATTLE_STATUS_WAITING:
			return "WAITING";
		case Lobbies::BATTLE_STATUS_PLAYING:
			return "PLAYING";
		case Lobbies::BATTLE_STATUS_SPECTATING:
			return "SPECTATING";
		default:
			return "INVALID";
		}
	};
	auto formatDuration = [](std::chrono::seconds duration) {
		auto total = std::max<long long>(0, duration.count());
		auto hours = total / 3600;
		auto minutes = total % 3600 / 60;
		auto seconds = total % 60;
		std::string result;

		if (hours)
			result += std::to_string(hours) + "h";
		if (minutes || hours)
			result += std::to_string(minutes) + "m";
		return result + std::to_string(seconds) + "s";
	};
	auto safeName = [](std::string name) {
		for (auto &c : name)
			if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
				c = '?';
		if (name.size() > 48)
			name = name.substr(0, 48) + "...";
		return name;
	};
	auto yesNo = [](bool value) { return value ? "yes" : "no"; };
	std::vector<std::string> outputChunks;
	auto storeChunk = [&outputChunks](std::string &chunk) {
		if (!chunk.empty()) {
			outputChunks.push_back(std::move(chunk));
			chunk.clear();
		}
	};

	unsigned tracked = 0;
	unsigned due = 0;
	unsigned seatExempt = 0;
	unsigned matchExempt = 0;
	unsigned spectators = 0;
	unsigned seatMismatches = 0;
	std::string details;
	{
		for (auto &connection : connections) {
		auto snapshot = connection->getAutoKickSnapshot();
		auto network = connection->getNetworkSnapshot();
		std::string role = "none";
		int machineId = -1;
		bool machineGame = false;
		uint64_t machineGeneration = 0;

		for (auto &[id, machine] : this->_machines) {
			if (machine.players[0] == connection.get())
				role = "P1";
			else if (machine.players[1] == connection.get())
				role = "P2";
			else if (std::find(machine.spectators.begin(), machine.spectators.end(), connection.get()) != machine.spectators.end())
				role = "spectator";
			else
				continue;
			machineId = id;
			machineGame = machine.gameInProgress;
			machineGeneration = machine.matchGeneration;
			break;
		}
		bool authoritativeSeat = role == "P1" || role == "P2";
		const bool exempt = snapshot.exempt();
		if (snapshot.battleSeatExempt)
			seatExempt++;
		if (snapshot.activeMatchExempt || snapshot.directMatchExempt)
			matchExempt++;
		if (role == "spectator")
			spectators++;
		if (authoritativeSeat != snapshot.battleSeatExempt)
			seatMismatches++;
		if (!exempt) {
			tracked++;
			if (enabled && snapshot.inactiveFor >= timeout)
				due++;
		}

		std::string decision;
		if (snapshot.battleSeatExempt && snapshot.activeMatchExempt)
			decision = "EXEMPT(seat+match)";
		else if (snapshot.battleSeatExempt)
			decision = "EXEMPT(seat)";
		else if (snapshot.activeMatchExempt)
			decision = "EXEMPT(match)";
		else if (snapshot.directMatchExempt)
			decision = "EXEMPT(host-list)";
		else if (!enabled)
			decision = "TRACKED(disabled)";
		else if (snapshot.inactiveFor >= timeout)
			decision = "KICK-DUE";
		else
			decision = "TRACKED";

		std::string remaining = "n/a";
		if (enabled && !exempt) {
			auto timeoutSeconds = std::chrono::duration_cast<std::chrono::seconds>(timeout);
			remaining = snapshot.inactiveFor >= timeoutSeconds ? "due" : formatDuration(timeoutSeconds - snapshot.inactiveFor);
		}
		auto activeMachine = connection->getActiveMachine();
		std::string line =
			"#" + std::to_string(connection->getId()) + " " + safeName(connection->getName()) +
			" | decision=" + decision +
			" inactive=" + formatDuration(snapshot.inactiveFor) +
			" source=server" +
			" clientFresh=" + yesNo(snapshot.clientReportFresh) +
			" clientAge=" + (snapshot.clientReportPresent ? formatDuration(snapshot.clientReportAge) : "n/a") +
			" clientIdle=" + (snapshot.clientReportPresent ? formatDuration(snapshot.clientReportedIdle) : "n/a") +
			" clientExempt=" + yesNo(snapshot.clientExempt) +
			" serverInactive=" + formatDuration(snapshot.serverInactiveFor) +
			" remaining=" + remaining +
			" last=" + snapshot.lastActivityReason +
			" | reported=" + statusName(snapshot.reportedStatus) +
			" view=" + statusName(connection->getBattleStatus()) +
			" stateAge=" + formatDuration(snapshot.stateAge) +
			" state=" + snapshot.lastStateReason +
			" nonPlayingPending=" + yesNo(snapshot.nonPlayingPending) +
			" nonPlayingFor=" + formatDuration(snapshot.nonPlayingFor) +
			" | activeMachine=" + (activeMachine ? std::to_string(*activeMachine) : "none") +
			" authoritativeMachine=" + (machineId >= 0 ? std::to_string(machineId) : "none") +
			" role=" + role +
			" game=" + yesNo(machineGame) +
			" seatFlag=" + yesNo(snapshot.battleSeatExempt) +
			" matchFlag=" + yesNo(snapshot.activeMatchExempt) +
			" detachedMatch=" + yesNo(snapshot.detachedMatchExempt) +
			" detachedContext=" + yesNo(snapshot.detachedContext) +
			" detachedRemaining=" + (snapshot.detachedContext ? formatDuration(snapshot.detachedMatchRemaining) : "n/a") +
			" generation=" + std::to_string(snapshot.matchGeneration) + "/" + std::to_string(machineGeneration) +
			" | rxIdle=" + formatDuration(network.receiveIdle) +
			" sendStall=" + formatDuration(network.sendStall) +
			" sendQueued=" + std::to_string(network.queuedBytes) +
			" closing=" + yesNo(network.closing);

			if (!details.empty() && details.size() + line.size() + 1 > 1150)
				storeChunk(details);
			if (!details.empty())
				details += '\n';
			details += line;
		}
	}
	storeChunk(details);

	std::string summary =
		"Auto-kick " + std::string(enabled ? "ACTIVE" : "STOPPED") +
		(enabled ? " timeout=" + std::to_string(timeout.count()) + "m" : "") +
		" | players=" + std::to_string(connections.size()) +
		" tracked=" + std::to_string(tracked) +
		" due=" + std::to_string(due) +
		" seatExempt=" + std::to_string(seatExempt) +
		" matchExempt=" + std::to_string(matchExempt) +
		" spectators=" + std::to_string(spectators) +
		" seatMismatches=" + std::to_string(seatMismatches) + ".";
	sendSystemMessageTo(author, summary, seatMismatches ? 0xFF8000 : 0xFFFF00);
	for (auto &chunk : outputChunks)
		sendSystemMessageTo(author, chunk, 0xFFFF00);
}

void Server::_fireworksCmd(Connection *author,const std::vector<std::string> &args)
{
    _state->requireOwner();
    auto reply=[&](const std::string &text) {
        if(author) { Lobbies::PacketMessage packet{-1,0,text}; author->send(&packet,sizeof(packet)); }
        else logLine()<<text;
    };
    if(args.size()==1 && args[0]=="status") { reply(_fireworksState.encode()); return; }
    if(args.size()==1 && args[0]=="stop") { ++_fireworksState.serial; _fireworksState.start=_fireworksState.end=0; }
    else if(!args.empty() && args[0]=="start" && args.size()<=3) {
        auto seconds=[](std::string s,int maximum) {
            const bool hours=!s.empty() && s.back()=='h';
            if(hours) s.pop_back();
            if(s.empty() || s.size()>5 || s.find_first_not_of("0123456789")!=std::string::npos) throw std::invalid_argument("number");
            const int unit=hours ? 3600 : 1;
            const int n=std::stoi(s);
            if(n>maximum/unit) throw std::invalid_argument("range");
            return n*unit;
        };
        try {
            const bool hoursOnly=args.size()==2 && !args[1].empty() && args[1].back()=='h';
            const int delay=args.size()>1 && !hoursOnly ? seconds(args[1],3600) : 2;
            const int duration=args.size()>2 || hoursOnly ?
                seconds(args.back(),FireworksControl::MaxDurationSeconds) : 480;
            if(duration<1) throw std::invalid_argument("duration");
            const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            ++_fireworksState.serial; _fireworksState.start=now+delay*1000; _fireworksState.end=_fireworksState.start+duration*1000;
        } catch(const std::exception &) { reply("Usage: /fireworks start <hours>h | start [delay 0..3600] [duration 1..86400 or 1h..24h] | stop | status"); return; }
    } else { reply("Usage: /fireworks start <hours>h | start [delay 0..3600] [duration 1..86400 or 1h..24h] | stop | status"); return; }
    Lobbies::PacketMessage packet{FireworksControl::Channel,0,_fireworksState.encode()};
    for(const auto &client:_recipients()) if(client->fireworksCapable) client->send(&packet,sizeof(packet));
    reply("Fireworks: "+_fireworksState.encode());
}
