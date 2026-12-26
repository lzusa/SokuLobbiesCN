#include "Server.hpp"
#include "NoticeFile.hpp"
#include "AsyncLog.hpp"
#include <filesystem>
#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <thread>
#include <vector>
#include <cstring>
#include <sstream>
#include <ctime>
#include <nlohmann/json.hpp>
#ifndef _WIN32
#include <dirent.h>
#include <sys/resource.h>
#endif
#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

#include "OpponentChat.hpp"

using namespace std::chrono_literals;
std::mutex logMutex;

static void require(bool condition, const char *message)
{
	if (!condition) throw std::runtime_error(message);
}

struct ServerConnectionTestAccess {
	static void session(Connection &c, const std::string &name) { c._name = c._realName = name; c._init.store(true); }
	static void room(Connection &c) { c._room = {"8.8.8.8", 10800, "", 0}; }
	static void uniqueId(Connection &c, unsigned long long id) { c._uniqueId = id; }
	static void age(Connection &c, std::chrono::seconds age) {
		std::lock_guard<std::mutex> lock(c._activityMutex);
		c._lastActivity = std::chrono::steady_clock::now() - age;
	}
	static void confirmNonPlaying(Connection &c) {
		std::lock_guard<std::mutex> lock(c._activityMutex);
		c._nonPlayingSince = std::chrono::steady_clock::now() - 11s;
	}
	static void lease(Connection &c, std::chrono::seconds remaining) {
		std::lock_guard<std::mutex> lock(c._activityMutex);
		c._detachedMatchAutoKickExpiresAt = std::chrono::steady_clock::now() + remaining;
	}
	static void receiveIdle(Connection &c, std::chrono::seconds idle) {
		c._lastReceiveMs.store(std::chrono::duration_cast<std::chrono::milliseconds>(
			(std::chrono::steady_clock::now() - idle).time_since_epoch()).count());
#ifdef SOKU_EPOLL_NETWORK
		c._wakeNetwork();
#endif
	}
	static void reset(Connection &c) { c._resetLobbyActivity(); }
	static void staleReport(Connection &c) { c._clientIdle.received -= 31s; }
	static bool message(Connection &c, const Lobbies::PacketMessage &packet, size_t &size) { return c._handlePacket(packet, size); }
	static void apply(Connection &c, OutboundQueue::Payload data, uint64_t generation) { c._applyQueued(std::move(data), generation); }
};

struct ServerTestAccess {
	static void publishNotice(Server &s, NoticeBoard::Notice notice) {
		owner(s, [&] { s._updateNotice(std::move(notice)); });
	}
	static void joinNotice(Server &s, Connection &c) {
		owner(s, [&] { c.noticeBoardCapable = true; s._sendNotice(c); });
	}
    static void fireworks(Server &s,const std::vector<std::string> &args) { owner(s,[&] { s._fireworksCmd(nullptr,args); }); }
    static FireworksControl::State fireworksState(Server &s) { return owner(s,[&] { return s._fireworksState; }); }
    static bool fireworksAdminOnly() { return !Server::_commands.count("fireworks") && Server::_adminCommands.count("fireworks"); }

	static std::string spectatorToken(Server &s) { return owner(s, [&] { return std::to_string(s._spectatorInstance) + "-17"; }); }
	static std::string spectatorSnapshot(Server &s) { return owner(s, [&] { return s._makeSpectatorSnapshot(); }); }
	template<class F> static auto owner(Server &s, F &&f) -> std::invoke_result_t<F> { return s._state->invoke(std::forward<F>(f)); }
	static void accept(Server &s, const std::shared_ptr<Connection> &c) { owner(s, [&] {
		s._infos.maxPlayers = 255; s._connections.push_back(c); s._prepareConnectionHandlers(*c);
	}); }
	static void attach(Server &s, const std::shared_ptr<Connection> &c, const std::string &name) { owner(s, [&] {
		ServerConnectionTestAccess::session(*c, name); s._infos.maxPlayers = 255;
		s._infos.currentPlayers++; s._connections.push_back(c); s._prepareConnectionHandlers(*c);
	}); }
	static void match(Server &s, Connection &a, Connection &b) { owner(s, [&] {
		a.setActiveMachine(0); b.setActiveMachine(0);
		a.setBattleSeatAutoKickExempt(true, "test-seat"); b.setBattleSeatAutoKickExempt(true, "test-seat");
		a.startAutoKickMatch(17); b.startAutoKickMatch(17);
		a.updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_PLAYING, 17);
		b.updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_PLAYING, 17);
		a.setPlaying(false); b.setPlaying(false);
		auto &machine = s._machines[0];
		machine.players = {&a, &b}; machine.gameInProgress = true; machine.matchGeneration = 17; machine.host = &a;
	}); }
	static void join(Server &s, Connection &c) { owner(s, [&] { s._onPlayerJoinArcade(c, 0, true); }); }
	static void leave(Server &s, Connection &c) { owner(s, [&] { s._leaveArcade(c); }); }
	static void spectator(Server &s, Connection &c) { owner(s, [&] { c.setActiveMachine(0); s._machines[0].spectators.push_back(&c); }); }
	static void configure(Server &s, const std::string &minutes) { owner(s, [&] { s._startAutoKickCmd(nullptr, {minutes}); }); }
	static void stop(Server &s) { owner(s, [&] { s._stopAutoKickCmd(nullptr, {}); }); }
	static bool enabled(Server &s) { return owner(s, [&] { return s._autoKickEnabled; }); }
	static void resetCheckClock(Server &s) { owner(s, [&] { s._lastAutoKickCheck = {}; }); }
	static void check(Server &s) { owner(s, [&] { s._lastAutoKickCheck = {}; s._checkInactivePlayers(); }); }
	static unsigned players(Server &s) { return owner(s, [&] { return s._infos.currentPlayers; }); }
	static std::string sanitize(Server &s, const std::string &name) { return owner(s, [&] { return s._sanitizeName(name, nullptr); }); }
	static void shutdown(Server &s) { s._shutdownConnections("Test finished"); }
	static void remember(Server &s, const std::shared_ptr<Connection> &c) { owner(s, [&] { s._connections.push_back(c); }); }
	static void connectionReport(Server &s, Connection &author, const std::vector<std::string> &args) { owner(s, [&] { s._checkConnectionsCmd(&author, args); }); }
	static bool diagnosticIsAdminOnly() { return !Server::_commands.count("checkconnections") && Server::_adminCommands.count("checkconnections"); }
	static void moveBroadcast(Server &s, uint32_t id) { owner(s, [&] { Lobbies::PacketMove packet{id, 1}; s._broadcast(&packet, sizeof(packet)); }); }
	static void message(Server &s, Connection &c, const std::string &text) { owner(s, [&] { c.onMessage(0, text); }); }
	static void networkTick(Server &s, bool publish, bool refresh = false) { owner(s, [&] {
		if (publish) s._nextNetworkGradePublish = {};
		if (refresh) s._nextNetworkGradeRefresh = {};
		s._updateNetworkQuality();
	}); }
	static void arcadeLeave(Server &s, Connection &c) { owner(s, [&] { c.onArcadeLeave(); }); }
	static std::shared_ptr<StateExecutor> executor(Server &s) { return s._state; }
#ifdef SOKU_EPOLL_NETWORK
	static NetworkReactor::Stats network(Server &s) { return s._network->stats(); }
#endif
	static std::function<bool()> membership(Server &s, Connection &c) {
		return owner(s, [&] { Server::Participant member{&c}; return std::function<bool()>([member] { return !!member; }); });
	}
	static void reap(Server &s) { owner(s, [&] {
		s._connections.erase(std::remove_if(s._connections.begin(), s._connections.end(),
			[](const std::shared_ptr<Connection> &c) { return !c->isConnected(); }), s._connections.end());
	}); }
	static bool rejectsForeignOwner(Server &s) {
		try { s._checkInactivePlayers(); } catch (const std::logic_error &) { return true; }
		return false;
	}
};

struct SocketPair {
#ifdef SOKU_EPOLL_NETWORK
	std::unique_ptr<sf::TcpSocket> accepted = std::make_unique<ServerTcpSocket>();
#else
	std::unique_ptr<sf::TcpSocket> accepted = std::make_unique<sf::TcpSocket>();
#endif
	sf::TcpSocket peer;
	SocketPair() {
		sf::TcpListener listener;
		require(listener.listen(0, sf::IpAddress::LocalHost) == sf::Socket::Done, "listen failed");
		require(peer.connect(sf::IpAddress::LocalHost, listener.getLocalPort()) == sf::Socket::Done, "connect failed");
		require(listener.accept(*accepted) == sf::Socket::Done, "accept failed");
		peer.setBlocking(false);
	}
};

static void waitUntil(const std::function<bool()> &ready)
{
	const auto deadline = std::chrono::steady_clock::now() + 5s;
	while (!ready() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(2ms);
	return require(ready(), "timed out waiting for connection state");
}

struct LobbyFixture {
	Server server;
	SocketPair p1, p2;
	std::shared_ptr<Connection> a = std::make_shared<Connection>(p1.accepted, nullptr);
	std::shared_ptr<Connection> b = std::make_shared<Connection>(p2.accepted, nullptr);
	LobbyFixture() {
		ServerTestAccess::attach(server, a, "TestHost");
		ServerTestAccess::attach(server, b, "TestClient");
	}
	~LobbyFixture() { ServerTestAccess::shutdown(server); }
};

static void noticeBoardUpdates()
{
	using namespace NoticeBoard;
	const auto file = std::filesystem::temp_directory_path() /
		("lobby-notice-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".txt");
	require(readFile(file) == Notice{}, "missing notice should withdraw");
	const std::string text = std::string(Chunk - 1, 'a') + u8"公告\r\n" + std::string(2000, 'z');
	std::ofstream(file, std::ios::binary) << "\xef\xbb\xbf" << text;
	const auto initial = readFile(file);
	require(initial && initial->text == text, "notice BOM or UTF-8 lost");
	std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) + 5s);
	const auto edited = readFile(file);
	require(edited && edited->revision() != initial->revision(), "file time must invalidate read marker");
	require(readFile(file)->revision() == edited->revision(), "unchanged notice invalidated read marker");
	std::ofstream(file, std::ios::binary) << std::string(MaxBytes + 1, 'x');
	require(!readFile(file), "oversized notice accepted");
	std::ofstream(file, std::ios::binary) << "\xe4\xb8";
	require(!readFile(file), "truncated UTF-8 accepted");
	std::ofstream(file, std::ios::binary) << " \r\n";
	require(readFile(file) == Notice{}, "blank notice should withdraw");
	std::filesystem::remove(file);

	LobbyFixture f;
	Receiver receiver;
	require(!receiver.accept("1 0 99999\nx") && !receiver.accept("1 1 2\nx"), "invalid notice frame accepted");
	auto read = [&](const Notice &notice) {
		std::optional<Notice> result;
		for (const auto &frame : notice.frames()) {
			require(!result, "partial notice published");
			Lobbies::PacketMessage packet{0, 0, ""};
			size_t offset = 0;
			waitUntil([&] {
				size_t received = 0;
				f.p1.peer.receive(reinterpret_cast<char *>(&packet) + offset, sizeof(packet) - offset, received);
				offset += received;
				return offset == sizeof(packet);
			});
			require(packet.channelId == Channel && packet.playerId == 0 && frame == packet.message, "wrong notice frame");
			result = receiver.accept(packet.message);
		}
		require(result == notice, "notice not reassembled");
	};
	ServerTestAccess::publishNotice(f.server, *initial);
	ServerTestAccess::joinNotice(f.server, *f.a);
	read(*initial);
	ServerTestAccess::publishNotice(f.server, *initial);
	ServerTestAccess::publishNotice(f.server, *edited);
	read(*edited);
	ServerTestAccess::publishNotice(f.server, {});
	read({});
	char byte;
	size_t received = 0;
	require(f.p2.peer.receive(&byte, 1, received) == sf::Socket::NotReady, "legacy player received notice");
}

static void spectatorEndpointCompatibility()
{
	LobbyFixture f;
	ServerTestAccess::match(f.server, *f.a, *f.b);
	ServerConnectionTestAccess::room(*f.a);
	const auto token = ServerTestAccess::spectatorToken(f.server);
	auto report = "/__specip " + token + " 1 1.1.1.1 10900 2606:4700:4700::1111 10800";
	ServerTestAccess::message(f.server, *f.b, report);
	auto snapshot = nlohmann::json::parse(ServerTestAccess::spectatorSnapshot(f.server));
	require(snapshot["games"][0]["spectator_candidates"].empty(), "unnegotiated extension accepted");
	require(snapshot["games"][0]["host_uid"] == 0 && snapshot["games"][0]["client_uid"] == 0, "unknown uniqueId not published as 0");
	ServerConnectionTestAccess::uniqueId(*f.a, 4350818483437999247ULL);
	ServerConnectionTestAccess::uniqueId(*f.b, 7);
	snapshot = nlohmann::json::parse(ServerTestAccess::spectatorSnapshot(f.server));
	require(snapshot["games"][0]["host_uid"] == 4350818483437999247ULL, "host uniqueId missing from snapshot");
	require(snapshot["games"][0]["client_uid"] == 7, "client uniqueId missing from snapshot");
	ServerTestAccess::message(f.server, *f.b, "/__speccap");
	ServerTestAccess::message(f.server, *f.b, "/__specip stale 1 1.1.1.1 10900 - 0");
	ServerTestAccess::message(f.server, *f.b, report);
	snapshot = nlohmann::json::parse(ServerTestAccess::spectatorSnapshot(f.server));
	require(snapshot["games"][0]["spectator_candidates"].size() == 2, "2P IPv4/IPv6 report missing");
	require(snapshot["games"][0]["spectator_candidates"][0]["role"] == "client", "2P report changes host identity");
	ServerTestAccess::message(f.server, *f.b, "/__specip " + token + " 0 - 0 - 0");
	snapshot = nlohmann::json::parse(ServerTestAccess::spectatorSnapshot(f.server));
	require(snapshot["games"][0]["spectating_allowed"] == false, "2P privacy setting ignored");
	SpectatorEndpoint::Report parsed;
	require(!SpectatorEndpoint::parse({"__specip", token, "1", "example.com", "10800", "-", "0"}, parsed), "hostname accepted");
	require(!SpectatorEndpoint::parse({"__specip", token, "1", "1.1.1.1", "65536", "-", "0"}, parsed), "invalid port accepted");
	require(SpectatorEndpoint::parse({"__specip", token, "1", "-", "0", "2606:4700:4700::1111", "10800"}, parsed), "IPv6-only report rejected");
	ServerTestAccess::leave(f.server, *f.b);
	ServerTestAccess::message(f.server, *f.b, report);
	snapshot = nlohmann::json::parse(ServerTestAccess::spectatorSnapshot(f.server));
	require(snapshot["games"].empty(), "late report revived a finished match");
}

static void chatOpponentUsesBattleSeats()
{
	LobbyFixture f;
	SocketPair watcherPair;
	auto watcher = std::make_shared<Connection>(watcherPair.accepted, nullptr);
	ServerTestAccess::attach(f.server, watcher, "TestWatcher");
	ServerTestAccess::match(f.server, *f.a, *f.b);
	ServerTestAccess::spectator(f.server, *watcher);
	// A stale PLAYING status must not make a spectator an opponent.
	watcher->setPlaying(false);
	for (const auto &player : {f.a, f.b, watcher})
		ServerTestAccess::message(f.server, *player, std::string(OpponentChat::Capability));
	ServerTestAccess::owner(f.server, [&] { f.a->onGameStart({"8.8.8.8", 10800, "", 0}); });

	auto read = [](sf::TcpSocket &socket, void *data, size_t size) {
		auto *out = static_cast<char *>(data);
		const auto deadline = std::chrono::steady_clock::now() + 2s;
		while (size && std::chrono::steady_clock::now() < deadline) {
			size_t received = 0;
			socket.receive(out, size, received);
			out += received;
			size -= received;
			if (!received) std::this_thread::sleep_for(2ms);
		}
		require(!size, "missing match notice");
	};
	auto checkOpponent = [&](sf::TcpSocket &socket, const Connection &opponent) {
		Lobbies::PacketMessage packet{0,0,""};
		read(socket, &packet, sizeof(packet));
		uint32_t id = 0;
		std::string name;
		require(*reinterpret_cast<const uint8_t *>(&packet) == Lobbies::OPCODE_MESSAGE && packet.channelId == OpponentChat::Channel &&
			packet.playerId == 0 && OpponentChat::decode(packet.message, id, name) &&
			id == opponent.getId() && name == opponent.getName(), "wrong chat opponent");
	};
	checkOpponent(f.p1.peer, *f.b);
	checkOpponent(f.p2.peer, *f.a);

	Lobbies::PacketGameStart start{"",0,"",0,false};
	read(watcherPair.peer, &start, sizeof(start));
	require(*reinterpret_cast<const uint8_t *>(&start) == Lobbies::OPCODE_GAME_START && start.spectator,
		"spectator must receive only the spectator start, not a chat opponent");
}

static void networkGradePublication()
{
	LobbyFixture f;
	const auto read = [](sf::TcpSocket &socket, const std::string &expected) {
		Lobbies::PacketMessage packet{0, 0, ""};
		size_t offset = 0;
		const auto deadline = std::chrono::steady_clock::now() + 2s;
		while (offset < sizeof(packet) && std::chrono::steady_clock::now() < deadline) {
			size_t received = 0;
			socket.receive(reinterpret_cast<char *>(&packet) + offset, sizeof(packet) - offset, received);
			offset += received;
			if (!received) std::this_thread::sleep_for(2ms);
		}
		require(offset == sizeof(packet) && packet.channelId == LobbyNetwork::Channel &&
			packet.playerId == 0 && expected == packet.message, "unexpected network grade message");
	};
	ServerTestAccess::owner(f.server, [&] {
		f.a->networkNextProbe = f.b->networkNextProbe = std::chrono::steady_clock::now() + 1h;
	});
	ServerTestAccess::message(f.server, *f.a, LobbyNetwork::Capability);
	read(f.p1.peer, "NET1");
	ServerTestAccess::networkTick(f.server, true);
	ServerTestAccess::owner(f.server, [&] {
		f.a->networkDisplayGrade.shown = 1;
		f.a->networkGradeDirty = true;
	});
	ServerTestAccess::message(f.server, *f.b, LobbyNetwork::Capability);
	const auto entry = "Q " + std::to_string(f.a->getId()) + ":";
	read(f.p2.peer, "NET1");
	read(f.p2.peer, entry + "1");
	ServerTestAccess::networkTick(f.server, true);
	read(f.p1.peer, entry + "1");
	read(f.p2.peer, entry + "1");
	ServerTestAccess::networkTick(f.server, true);
	ServerTestAccess::owner(f.server, [&] {
		f.a->networkDisplayGrade.shown = 2;
		f.a->networkGradeDirty = true;
	});
	ServerTestAccess::networkTick(f.server, true);
	read(f.p1.peer, entry + "2");
	read(f.p2.peer, entry + "2");
	ServerTestAccess::networkTick(f.server, true, true);
	read(f.p1.peer, entry + "2");
	read(f.p2.peer, entry + "2");
}

static void authoritativeIdle()
{
	LobbyFixture f;
	ServerConnectionTestAccess::age(*f.a, 30min);
	require(f.a->shouldAutoKick(20min), "legacy client stopped using server timer");
	for (const auto *control : {"/__idlecap", "/__blockcap", "/__blockreset", "/__blockready", "/__fwcap", "/__speccap"})
		ServerTestAccess::message(f.server, *f.a, control);
	require(f.a->shouldAutoKick(20min), "background sync reset inactivity");
	ServerTestAccess::spectator(f.server, *f.a);
	for (const auto *report : {"/__idle 0 1", "/__idle 0 0", "/__idle 3 0"}) {
		ServerTestAccess::message(f.server, *f.a, report);
		require(f.a->shouldAutoKick(20min), "unverified report reset spectator time");
	}
	ServerConnectionTestAccess::staleReport(*f.a);
	require(!f.a->getAutoKickSnapshot().clientReportFresh && f.a->shouldAutoKick(20min), "expired report altered timer");
	ServerTestAccess::message(f.server, *f.a, "hello");
	f.a->reportClientIdle(1800, false);
	require(!f.a->shouldAutoKick(20min), "late report erased chat");
	ServerConnectionTestAccess::reset(*f.a);
	require(!f.a->getAutoKickSnapshot().clientReportPresent, "new session retained report");
	f.a->reportClientIdle(999, true);
	require(!f.a->getAutoKickSnapshot().clientReportPresent, "invalid exempt duration accepted");

	MessageAdmission limiter;
	const auto now = MessageAdmission::Clock::now();
	for (int i = 0; i < 6; ++i) require(limiter.admit("/help", 1024, now).allowed, "command budget");
	require(!limiter.admit("/help", 1024, now).allowed, "commands not limited");
	require(limiter.admit("/__idlecap", 1024, now).allowed, "capability shared command budget");
	for (int i = 0; i < 5; ++i) require(limiter.admit("/__idle 0 1", 1024, now).allowed, "idle budget");
	require(!limiter.admit("/__idle 0 1", 1024, now).allowed, "unlimited idle reports");
}

static void seatAndMatchProtection()
{
	LobbyFixture f;
	ServerTestAccess::configure(f.server, "20");
	ServerTestAccess::join(f.server, *f.a);
	ServerConnectionTestAccess::age(*f.a, 30min);
	ServerConnectionTestAccess::age(*f.b, 30min);
	ServerTestAccess::join(f.server, *f.b); // Both fixture players are client-only.
	require(!f.b->getActiveMachine() && f.b->shouldAutoKick(20min), "failed setup reset inactivity");
	f.a->reportClientIdle(1800, false);
	require(!f.a->shouldAutoKick(20min), "bad report overrode confirmed waiting seat");
	ServerTestAccess::match(f.server, *f.a, *f.b);
	for (auto player : {f.a, f.b}) {
		ServerConnectionTestAccess::age(*player, 30min);
		player->reportClientIdle(1800, false);
		player->updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_IDLE);
	}
	ServerConnectionTestAccess::staleReport(*f.b);
	ServerTestAccess::check(f.server);
	require(!f.a->isClosing() && !f.b->isClosing(), "active match kicked on stale or conflicting report");
	ServerTestAccess::leave(f.server, *f.a);
	f.b->reportClientIdle(1800, false);
	require(!f.b->shouldAutoKick(20min), "late report erased match end");
	ServerConnectionTestAccess::age(*f.b, 30min);
	f.b->reportClientIdle(0, true);
	require(f.b->shouldAutoKick(20min), "closed match restored by late exemption");
}

static void directPlayProtection()
{
	LobbyFixture f;
	ServerTestAccess::configure(f.server, "20");
	ServerConnectionTestAccess::age(*f.a, 30min);
	f.a->updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_PLAYING);
	require(f.a->shouldAutoKick(20min), "unconfirmed PLAYING reset inactivity");
	f.a->reportClientIdle(0, true);
	require(f.a->getAutoKickSnapshot().directMatchExempt, "host list game not protected");
	ServerConnectionTestAccess::age(*f.a, 30min);
	ServerTestAccess::check(f.server);
	require(!f.a->isClosing(), "host list player kicked");
	f.a->updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_IDLE);
	require(!f.a->getAutoKickSnapshot().exempt() && !f.a->shouldAutoKick(20min), "direct match end lost reset");
	ServerTestAccess::spectator(f.server, *f.a);
	ServerConnectionTestAccess::age(*f.a, 30min);
	f.a->reportClientIdle(0, true);
	f.a->updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_PLAYING);
	require(f.a->shouldAutoKick(20min), "spectator was treated as direct player");
}

static void rejoinDuringPlay()
{
	SocketPair replacement;
	LobbyFixture f;
	ServerTestAccess::configure(f.server, "20");
	ServerTestAccess::match(f.server, *f.a, *f.b);
	f.p1.peer.disconnect(); // Only the lobby socket drops. The game itself is peer-to-peer.
	waitUntil([&] { return !f.a->isConnected(); });
	auto resumed = std::make_shared<Connection>(replacement.accepted, nullptr);
	ServerTestAccess::attach(f.server, resumed, "TestHost");
	auto send = [&](const auto &packet) {
		size_t sent = 0;
		require(replacement.peer.send(&packet, sizeof(packet), sent) == sf::Socket::Done &&
			sent == sizeof(packet), "resume packet failed");
	};
	send(Lobbies::PacketBattleStatusUpdate{0, Lobbies::BATTLE_STATUS_PLAYING});
	send(Lobbies::PacketMessage{0, 0, "/__idlecap"});
	send(Lobbies::PacketMessage{0, 0, "/__idle 0 1"});
	send(Lobbies::PacketPosition{0, 40, 50, 0, Lobbies::BATTLE_STATUS_PLAYING});
	waitUntil([&] { return resumed->getNetworkSnapshot().stateApplied >= 4; });
	require(resumed->getBattleStatus() == Lobbies::BATTLE_STATUS_PLAYING && !resumed->getActiveMachine() &&
		resumed->getAutoKickSnapshot().directMatchExempt, "fresh connection did not recover playing presence");
	require(f.b->getAutoKickSnapshot().detachedMatchExempt, "surviving peer lost its protection");
	for (auto player : {resumed, f.b}) ServerConnectionTestAccess::age(*player, 30min);
	ServerTestAccess::check(f.server);
	require(!resumed->isClosing() && !f.b->isClosing(), "reconnected players kicked mid-match");
	send(Lobbies::PacketBattleStatusUpdate{0, Lobbies::BATTLE_STATUS_IDLE});
	send(Lobbies::PacketArcadeLeave{0});
	send(Lobbies::PacketMessage{0, 0, "/__idle 0 0"});
	waitUntil([&] { return resumed->getNetworkSnapshot().stateApplied >= 7; });
	require(!resumed->getAutoKickSnapshot().exempt() && !resumed->shouldAutoKick(20min), "return did not restart idle time");
	send(Lobbies::PacketBattleStatusUpdate{0, Lobbies::BATTLE_STATUS_SPECTATING});
	send(Lobbies::PacketPosition{0, 40, 50, 0, Lobbies::BATTLE_STATUS_SPECTATING});
	waitUntil([&] { return resumed->getNetworkSnapshot().stateApplied >= 9; });
	ServerConnectionTestAccess::age(*resumed, 30min);
	require(resumed->getBattleStatus() == Lobbies::BATTLE_STATUS_SPECTATING && resumed->shouldAutoKick(20min),
		"spectator inherited playing exemption");
}

static void detachedRecovery()
{
	SocketPair pair;
	Connection c(pair.accepted, nullptr);
	c.startAutoKickMatch(42);
	c.detachAutoKickMatch("peer-lobby-disconnected");
	ServerConnectionTestAccess::age(c, 30min);
	c.reportClientIdle(1800, false);
	c.updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_IDLE);
	require(!c.shouldAutoKick(20min), "one IDLE report removed exemption");
	ServerConnectionTestAccess::confirmNonPlaying(c);
	c.updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_IDLE);
	require(!c.getAutoKickSnapshot().activeMatchExempt, "sustained IDLE not recognized");
	require(c.getAutoKickSnapshot().inactiveFor < 1s, "IDLE did not restart inactivity");
	c.updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_PLAYING);
	require(c.getAutoKickSnapshot().activeMatchExempt, "detached PLAYING could not restore authorization");
	ServerConnectionTestAccess::lease(c, 1s);
	c.updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_PLAYING);
	require(c.getAutoKickSnapshot().detachedMatchRemaining > 2h, "PLAYING did not renew lease");
	c.clearAutoKickMatch("explicit-leave", true);
	c.updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_PLAYING);
	require(!c.getAutoKickSnapshot().activeMatchExempt, "unauthorized PLAYING granted exemption");
}

static void leaseExpiry()
{
	SocketPair pair;
	Connection c(pair.accepted, nullptr);
	c.startAutoKickMatch(42); c.detachAutoKickMatch("peer-lost");
	ServerConnectionTestAccess::age(c, 4h);
	ServerConnectionTestAccess::lease(c, -1s);
	require(!c.shouldAutoKick(20min), "lease expiry immediately kicked player");
	ServerConnectionTestAccess::lease(c, -21min);
	require(c.shouldAutoKick(20min), "expired lease never restarted inactivity");
}

static void hostDisconnectAndLeave()
{
	LobbyFixture f;
	ServerTestAccess::match(f.server, *f.a, *f.b);
	f.a->kick("Timed out");
	waitUntil([&] { return !f.a->isConnected(); });
	require(ServerTestAccess::players(f.server) == 1, "disconnect count incorrect");
	require(!f.b->getActiveMachine() && f.b->getAutoKickSnapshot().activeMatchExempt, "host loss did not preserve client match");
	f.b->updateAutoKickBattleStatus(Lobbies::BATTLE_STATUS_PLAYING);
	ServerConnectionTestAccess::age(*f.b, 30min);
	require(!f.b->shouldAutoKick(20min), "detached client counted as inactive");
	ServerTestAccess::arcadeLeave(f.server, *f.b); // No preceding IDLE and no machine left on the server.
	require(!f.b->getAutoKickSnapshot().activeMatchExempt && f.b->getAutoKickSnapshot().matchGeneration == 0,
		"detached explicit leave retained exemption");
	require(f.b->getAutoKickSnapshot().inactiveFor < 1s, "leave did not restart inactivity");
}

static void explicitRoomClose()
{
	LobbyFixture f;
	ServerTestAccess::match(f.server, *f.a, *f.b);
	ServerTestAccess::leave(f.server, *f.a);
	require(!f.a->getAutoKickSnapshot().activeMatchExempt && !f.b->getAutoKickSnapshot().activeMatchExempt,
		"explicit room close leaked match exemptions");
	require(f.a->getAutoKickSnapshot().matchGeneration == 0 && f.b->getAutoKickSnapshot().matchGeneration == 0,
		"explicit room close retained authorization");
}

static void spectatorAndWaiting()
{
	LobbyFixture f;
	ServerTestAccess::spectator(f.server, *f.a);
	ServerConnectionTestAccess::age(*f.a, 30min);
	ServerTestAccess::leave(f.server, *f.a);
	require(f.a->shouldAutoKick(20min), "spectator leave incorrectly reset activity");
	f.b->setBattleSeatAutoKickExempt(true, "waiting");
	ServerConnectionTestAccess::age(*f.b, 30min);
	require(!f.b->shouldAutoKick(20min), "waiting seat was not exempt");
}

static void intervalAndStop()
{
	LobbyFixture f;
	for (const auto invalid : {"0", "-18446744073709551615", "9223372036854775807", "20x"}) {
		ServerTestAccess::configure(f.server, invalid);
		require(!ServerTestAccess::enabled(f.server), "invalid interval accepted");
	}
	ServerTestAccess::configure(f.server, "20");
	ServerConnectionTestAccess::age(*f.a, 30min);
	ServerTestAccess::configure(f.server, "10");
	require(f.a->getAutoKickSnapshot().inactiveFor < 1s, "reconfiguration did not restart timer");
	ServerTestAccess::stop(f.server);
	ServerConnectionTestAccess::age(*f.a, 30min);
	ServerTestAccess::check(f.server);
	require(!f.a->isClosing(), "stopped auto-kick still kicked player");
}

static void closeOnce()
{
	SocketPair pair;
	Connection c(pair.accepted, nullptr);
	std::atomic<unsigned> callbacks{0};
	c.onDisconnect = [&](const std::string &) { callbacks.fetch_add(1); };
	c.startThread();
	std::vector<std::thread> kickers;
	for (unsigned i = 0; i < 16; ++i) kickers.emplace_back([&] { c.kick("Concurrent test"); });
	for (auto &thread : kickers) thread.join();
	c.waitForClose();
	require(callbacks.load() == 1, "disconnect callback executed more than once");
}

static void stopDuringCheck()
{
	LobbyFixture f;
	ServerTestAccess::configure(f.server, "20");
	ServerConnectionTestAccess::age(*f.a, 30min);
	// Stop and timer now share a FIFO owner; a check cannot retain stale config.
	ServerTestAccess::owner(f.server, [&] {
		ServerTestAccess::stop(f.server);
		ServerTestAccess::check(f.server);
	});
	require(!f.a->isClosing(), "check ignored serialized stop command");
}

static void queuedBackpressure()
{
	SocketPair pair;
	Connection c(pair.accepted, nullptr);
	c.onDisconnect = [](const std::string &) {};
	std::vector<char> payload(3u * 1024u * 1024u);
	for (size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(i % 251);
	const auto started = std::chrono::steady_clock::now();
	c.send(payload.data(), payload.size());
	require(c.getNetworkSnapshot().peakQueuedBytes == payload.size(), "queue high water mark missing");
	require(std::chrono::steady_clock::now() - started < 100ms, "send blocked broadcast caller");
	c.startThread();
	std::this_thread::sleep_for(400ms); // Receiver deliberately stops reading beyond the old 250ms limit.
	require(c.isConnected() && !c.isClosing(), "temporary backpressure disconnected peer");
	std::vector<char> received;
	const auto deadline = std::chrono::steady_clock::now() + 10s;
	while (received.size() < payload.size() && std::chrono::steady_clock::now() < deadline) {
		char buffer[32768]; size_t count = 0;
		pair.peer.receive(buffer, sizeof(buffer), count);
		received.insert(received.end(), buffer, buffer + count);
		if (!count) std::this_thread::sleep_for(1ms);
	}
	c.kick("Finished"); c.waitForClose();
	require(received == payload, "partial TCP sends lost or reordered bytes");
	require(c.getNetworkSnapshot().sentBytes >= payload.size(), "sent-byte diagnostics lost partial writes");
}

static void queueLimit()
{
	SocketPair pair;
	Connection c(pair.accepted, nullptr);
	std::vector<char> payload(4u * 1024u * 1024u, 'x');
	c.send(payload.data(), payload.size());
	c.send(payload.data(), 1);
	require(c.isClosing(), "send queue overflow not bounded");
	require(c.getNetworkSnapshot().queuedBytes <= payload.size(), "send queue grew beyond cap");
}

static void receiveGrace()
{
	SocketPair pair;
	Connection c(pair.accepted, nullptr);
	c.onDisconnect = [](const std::string &) {};
	ServerConnectionTestAccess::receiveIdle(c, 125s);
	c.startThread();
	std::this_thread::sleep_for(30ms);
	require(!c.isClosing(), "receive grace was skipped");
	ServerConnectionTestAccess::receiveIdle(c, 151s);
	waitUntil([&] { return !c.isConnected(); });
	c.waitForClose();
	require(c.getNetworkSnapshot().closeReason.find("Timed out") != std::string::npos, "wrong receive timeout reason");
}

static void nameAndSessionReset()
{
	Server s;
	SocketPair pair;
	auto c = std::make_shared<Connection>(pair.accepted, nullptr);
	ServerConnectionTestAccess::session(*c, "SameName");
	ServerTestAccess::remember(s, c);
	require(ServerTestAccess::sanitize(s, "SameName") != "SameName", "active name not reserved");
	require(c->consumeLobbyMembership(), "membership not consumed");
	require(!c->consumeLobbyMembership(), "membership consumed twice");
	require(ServerTestAccess::sanitize(s, "SameName") == "SameName", "list-only connection retained old name");
	c->startAutoKickMatch(42); c->detachAutoKickMatch("peer-lost");
	ServerConnectionTestAccess::age(*c, 30min);
	ServerConnectionTestAccess::reset(*c);
	require(!c->getAutoKickSnapshot().activeMatchExempt && c->getAutoKickSnapshot().matchGeneration == 0,
		"new lobby session inherited old match");
	require(c->getAutoKickSnapshot().inactiveFor < 1s, "new lobby session inherited inactivity");
}

static void lobbyRejoinProtocol()
{
	Server server;
	SocketPair firstPair, secondPair;
	auto first = std::make_shared<Connection>(firstPair.accepted, nullptr);
	auto second = std::make_shared<Connection>(secondPair.accepted, nullptr);
	ServerTestAccess::accept(server, first);
	ServerTestAccess::accept(server, second);
	auto sendPacket = [](sf::TcpSocket &socket, const void *packet, size_t size) {
        size_t sent = 0;
		require(socket.send(packet, size, sent) == sf::Socket::Done && sent == size, "test handshake send failed");
	};
	unsigned char version[16]{};
	Lobbies::PacketHello hello{{}, version, "RepeatedName", {}, {}};
	try {
		sendPacket(firstPair.peer, &hello, sizeof(hello));
		waitUntil([&] { return first->isInit() && ServerTestAccess::players(server) == 1; });
		for (unsigned i = 0; i < 6; ++i) require(first->admitMessage("test").allowed, "fresh session chat allowance missing");
		first->startAutoKickMatch(42); first->detachAutoKickMatch("test-peer-lost");
		Lobbies::PacketPlayerLeave leave{0};
		sendPacket(firstPair.peer, &leave, sizeof(leave));
		waitUntil([&] { return !first->isInit() && ServerTestAccess::players(server) == 0; });
		require(first->isConnected(), "returning to list closed reusable TCP connection");
		require(first->getAutoKickSnapshot().matchGeneration == 0, "lobby leave retained match context");
		sendPacket(secondPair.peer, &hello, sizeof(hello));
		waitUntil([&] { return second->isInit() && ServerTestAccess::players(server) == 1; });
		require(second->getName() == "RepeatedName", "list connection reserved departed player's name");
		ServerConnectionTestAccess::age(*first, 30min);
		sendPacket(firstPair.peer, &hello, sizeof(hello));
		waitUntil([&] { return first->isInit() && ServerTestAccess::players(server) == 2; });
		require(first->getName() == "RepeatedName0", "active duplicate name was not distinguished");
		require(first->getNetworkSnapshot().messages.accepted[0] == 6, "HELLO reset TCP-lifetime admission counters");
		require(first->getAutoKickSnapshot().inactiveFor < 1s && !first->getAutoKickSnapshot().activeMatchExempt,
			"rejoin inherited old inactivity or exemption");
	} catch (...) { ServerTestAccess::shutdown(server); throw; }
	ServerTestAccess::shutdown(server);
	require(ServerTestAccess::players(server) == 0, "shutdown lost or duplicated membership cleanup");
}

static void admissionRefillAndIsolation()
{
	MessageAdmission limiter, otherPlayer;
	const auto now = MessageAdmission::Clock::time_point{};
	const auto bytes = sizeof(Lobbies::PacketMessage);
	for (unsigned i = 0; i < 6; ++i) require(limiter.admit("hello", bytes, now).allowed, "normal chat burst rejected");
	auto limited = limiter.admit("hello", bytes, now);
	require(!limited.allowed && limited.notify && !limited.disconnect, "ordinary excess should warn, not disconnect");
	require(!limiter.admit("hello", bytes, now).notify, "rate-limit warnings amplified flood");
	require(otherPlayer.admit("hello", bytes, now).allowed, "another connection inherited throttling");
	require(limiter.admit("hello", bytes, now + 500ms).allowed, "chat token did not refill");
	require(!limiter.admit("hello", bytes, now + 500ms).allowed, "refill exceeded allowance");
	for (unsigned i = 0; i < 6; ++i) require(limiter.admit("hello", bytes, now + 1h).allowed, "idle refill failed");
	require(!limiter.admit("hello", bytes, now + 1h).allowed, "idle accumulated unlimited burst");
	const auto stats = limiter.snapshot();
	require(stats.notices == 2 && stats.dropped[0] == 4, "admission diagnostics incorrect");
}

static void admissionCommandClasses()
{
	using Kind = MessageAdmission::Kind;
	const auto now = MessageAdmission::Clock::time_point{};
	const auto bytes = sizeof(Lobbies::PacketMessage);
	MessageAdmission limiter;
	for (unsigned i = 0; i < 6; ++i) require(limiter.admit(i % 2 ? "/msg 2 test" : "test", bytes, now).allowed, "shared chat allowance failed");
	require(!limiter.admit("/m\\sg 2 test", bytes, now).allowed, "escaped private command bypassed shared allowance");
	require(limiter.admit("/help", bytes, now).allowed, "chat throttling consumed ordinary command budget");
	require(limiter.admit("/report reason", bytes, now).allowed, "chat throttling prevented report");
	require(limiter.admit("/report @name reason", bytes, now).allowed, "report burst rejected");
	require(!limiter.admit("/report reason", bytes, now).allowed, "reports were not limited independently");
	require(limiter.admit("/__blockcap", bytes, now).allowed, "chat throttling consumed blacklist capability allowance");
	for (unsigned i = 0; i < 1024; ++i)
		require(limiter.admit("/__blockname 54657374", bytes, now).allowed, "legitimate large blacklist sync used chat budget");
	require(limiter.admit("/__blockready", bytes, now).allowed, "large sync lost READY");
	require(MessageAdmission::classify("/__blockfake x") == Kind::Command, "unknown internal prefix bypassed command limits");
	require(MessageAdmission::classify("/reporter x") == Kind::Command, "prefix mistaken for exact command");
	require(MessageAdmission::classify("/m\\sg\t2 test") == Kind::PrivateMessage, "escaped command classification differs from parser");
}

static void admissionHardBounds()
{
	const auto now = MessageAdmission::Clock::time_point{};
	const auto bytes = sizeof(Lobbies::PacketMessage);
	MessageAdmission limiter;
	for (unsigned i = 0; i < 128; ++i)
		require(!limiter.admit("flood", bytes, now).disconnect, "hard ceiling triggered prematurely");
	require(limiter.admit("flood", bytes, now).disconnect, "rejected attempts bypassed hard abuse ceiling");
	MessageAdmission sync;
	for (unsigned i = 0; i < 4096; ++i)
		require(sync.admit("/__blockname 61", bytes, now).allowed, "sync burst smaller than documented");
	auto denied = sync.admit("/__blockready", bytes, now);
	require(!denied.allowed && denied.disconnect, "incomplete blacklist sync was silently accepted");
	MessageAdmission oversized;
	require(oversized.admit("hello", 300 * 1024, now).disconnect, "wire-byte budget was not enforced");
}

static void sustainedSpamModel()
{
	MessageAdmission spammer, normal;
	const auto started = MessageAdmission::Clock::time_point{};
	const auto bytes = sizeof(Lobbies::PacketMessage);
	unsigned accepted = 0;
	for (unsigned i = 0; i < 3000; ++i) {
		const auto now = started + std::chrono::milliseconds(i * 20); // 50/s for one minute.
		const auto decision = spammer.admit("spam", bytes, now);
		require(!decision.disconnect, "sustained ordinary spam should be throttled, not mass-disconnect peers");
		accepted += decision.allowed;
		if (i % 50 == 0) require(normal.admit("normal", bytes, now).allowed, "normal user impacted by another sender");
	}
	require(accepted >= 124 && accepted <= 126, "flood fanout was not bounded to configured allowance");
	require(spammer.snapshot().notices <= 12, "warning traffic not bounded during sustained spam");
}

static void boundedMessageField()
{
	SocketPair pair;
	Connection c(pair.accepted, nullptr);
	ServerConnectionTestAccess::session(c, "Test");
	size_t length = 0;
	c.onMessage = [&](uint8_t, const std::string &message) { length = message.size(); };
	Lobbies::PacketMessage packet{0, 0, ""};
	std::memset(packet.message, 'x', sizeof(packet.message)); // Intentionally no NUL.
	size_t size = sizeof(packet) - 1;
	require(!ServerConnectionTestAccess::message(c, packet, size), "incomplete message was dispatched");
	require(length == 0, "partial message invoked callback");
	size = sizeof(packet);
	require(ServerConnectionTestAccess::message(c, packet, size), "full-width message rejected");
	require(length == sizeof(packet.message) && size == 0, "message read beyond fixed-width field");
}

static void spamDoesNotStarveControl()
{
	LobbyFixture f;
	const auto chatIndex = static_cast<size_t>(MessageAdmission::Kind::Chat);
	std::vector<char> packets;
	Lobbies::PacketMessage chat{0, 0, "burst test"};
	for (unsigned i = 0; i < 100; ++i) {
		const auto data = reinterpret_cast<const char *>(&chat);
		packets.insert(packets.end(), data, data + sizeof(chat));
	}
	Lobbies::PacketPosition heartbeat{0, 40, 50, 0, Lobbies::BATTLE_STATUS_PLAYING};
	const auto data = reinterpret_cast<const char *>(&heartbeat);
	packets.insert(packets.end(), data, data + sizeof(heartbeat));
	size_t offset = 0;
	const auto deadline = std::chrono::steady_clock::now() + 5s;
	while (offset < packets.size() && std::chrono::steady_clock::now() < deadline) {
		size_t sent = 0;
		const auto status = f.p1.peer.send(packets.data() + offset, packets.size() - offset, sent);
		require(status != sf::Socket::Error && status != sf::Socket::Disconnected, "test burst send failed");
		offset += sent;
		if (!sent) std::this_thread::sleep_for(1ms);
	}
	require(offset == packets.size(), "test burst did not finish sending");
	waitUntil([&] { return f.a->getNetworkSnapshot().stateApplied >= 101; });
	const auto snapshot = f.a->getNetworkSnapshot();
	require(snapshot.messages.dropped[chatIndex] >= 85, "spam reached broadcast instead of admission gate");
	require(snapshot.receivedBytes >= packets.size(), "receive-byte diagnostics incorrect");
	require(f.a->getAutoKickSnapshot().reportedStatus == Lobbies::BATTLE_STATUS_PLAYING, "chat flood prevented match-status heartbeat");
	require(!f.a->isClosing() && !f.b->isClosing(), "ordinary burst disconnected a participant");
	ServerTestAccess::message(f.server, *f.b, "normal user");
	require(f.b->getNetworkSnapshot().messages.accepted[chatIndex] == 1, "same-IP normal user shared spam limits");
	ServerTestAccess::arcadeLeave(f.server, *f.a);
	require(!f.a->isClosing(), "chat throttling blocked explicit machine leave");
}

static void crowdedLobbyIsolation()
{
	Server server;
	std::vector<std::unique_ptr<SocketPair>> pairs;
	std::vector<std::shared_ptr<Connection>> connections;
	try {
		for (unsigned i = 0; i < 200; ++i) {
			pairs.emplace_back(std::make_unique<SocketPair>());
			auto c = std::make_shared<Connection>(pairs.back()->accepted, nullptr);
			ServerTestAccess::attach(server, c, "LoadTest" + std::to_string(i));
			connections.push_back(c);
		}
		for (unsigned i = 0; i < 1000; ++i) ServerTestAccess::message(server, *connections[0], "crowded lobby flood");
		waitUntil([&] { return !connections[0]->isConnected(); });
		for (size_t i = 1; i < connections.size(); ++i) {
			require(connections[i]->isConnected() && !connections[i]->isClosing(), "spammer disconnected an innocent crowded-lobby peer");
			require(connections[i]->getNetworkSnapshot().peakQueuedBytes < 64 * 1024, "chat flood amplified into recipient queue growth");
		}
		ServerTestAccess::message(server, *connections[1], "normal user still works");
		require(connections[1]->getNetworkSnapshot().messages.accepted[0] == 1, "crowded-lobby admission leaked across users");
		require(ServerTestAccess::players(server) == 199, "flood source cleanup affected other memberships");
	} catch (...) { ServerTestAccess::shutdown(server); throw; }
	ServerTestAccess::shutdown(server);
}

static void connectionDiagnostics()
{
	LobbyFixture f;
	f.a->admitMessage("diagnostic test");
	require(ServerTestAccess::diagnosticIsAdminOnly(), "connection diagnostic exposed as public command");
	ServerTestAccess::connectionReport(f.server, *f.b, {"@TestHost"});
	std::vector<char> bytes;
	const auto deadline = std::chrono::steady_clock::now() + 500ms;
	while (std::chrono::steady_clock::now() < deadline) {
		char buffer[32768]; size_t count = 0;
		f.p2.peer.receive(buffer, sizeof(buffer), count);
		bytes.insert(bytes.end(), buffer, buffer + count);
		if (!count) std::this_thread::sleep_for(1ms);
	}
	std::string text;
	for (size_t offset = 0; offset + sizeof(Lobbies::PacketMessage) <= bytes.size(); offset += sizeof(Lobbies::PacketMessage)) {
		const auto &packet = *reinterpret_cast<const Lobbies::PacketMessage *>(bytes.data() + offset);
		require(static_cast<unsigned char>(bytes[offset]) == Lobbies::OPCODE_MESSAGE, "unexpected diagnostic frame");
		text.append(packet.message, strnlen(packet.message, sizeof(packet.message)));
	}

	require(text.find("Connections=1") != std::string::npos, "connection diagnostic name filter failed");
	require(text.find("TestClient") == std::string::npos, "connection diagnostic filter leaked other rows");
	require(text.find("chat=1/0") != std::string::npos, "diagnostic missing admission counters");
	require(text.find("oldestMs=") != std::string::npos && text.find("handlerMaxUs=") != std::string::npos,
		"diagnostic missing queue age or handler timings");
}

static void outboundSharingAndBarriers()
{
	using Traffic = OutboundQueue::Traffic;
	OutboundQueue first, second;
	const auto old = OutboundQueue::copy("old", 3);
	const auto latest = OutboundQueue::copy("new", 3);
	first.push(old, Traffic::Position, 7); second.push(old, Traffic::Position, 7);
	require(first.front().data.get() == second.front().data.get(), "broadcast payload was copied per recipient");
	first.push(latest, Traffic::Position, 7);
	require(first.stats().frames == 1 && first.stats().coalescedPosition == 1 && first.front().data == latest, "pending position did not coalesce");
	first.push(OutboundQueue::copy("leave", 5));
	first.push(old, Traffic::Position, 7);
	require(first.stats().frames == 3 && first.front().data == latest, "position coalesced across control barrier");
	first.front().started = true; first.consume(1);
	first.discardUnstarted();
	first.push(OutboundQueue::copy("kick", 4));
	require(first.stats().frames == 2 && first.front().offset == 1, "close discarded partial TCP frame");
	first.consume(2);
	require(first.front().data->size() == 4 && std::string(first.front().data->begin(), first.front().data->end()) == "kick", "close frame order changed");
	OutboundQueue chatBarrier;
	chatBarrier.push(old, Traffic::Position, 7); chatBarrier.push(old, Traffic::Chat); chatBarrier.push(latest, Traffic::Position, 7);
	require(chatBarrier.stats().frames == 3, "position crossed chat ordering barrier");
	OutboundQueue pinned;
	pinned.push(old, Traffic::Position, 7); pinned.front().started = true;
	pinned.push(latest, Traffic::Position, 7);
	require(pinned.stats().frames == 2 && pinned.front().data == old, "in-flight zero-progress frame was replaced");
}

static void outboundControlReserve()
{
	using Traffic = OutboundQueue::Traffic;
	using Result = OutboundQueue::Result;
	OutboundQueue queue;
	auto chat = std::make_shared<const std::vector<char>>(32 * 1024, 'c');
	for (unsigned i = 0; i < 4; ++i) require(queue.push(chat, Traffic::Chat) == Result::Queued, "chat soft budget too small");
	require(queue.push(chat, Traffic::Chat) == Result::Dropped, "chat overflow disconnected recipient instead of shedding");
	queue.front().started = true; queue.consume(17);
	auto control = std::make_shared<const std::vector<char>>(OutboundQueue::MAX_BYTES - chat->size(), 'k');
	require(queue.push(control) == Result::Queued, "control could not evict unstarted chat");
	require(queue.stats().droppedChat == 4 && queue.stats().bytes <= OutboundQueue::MAX_BYTES, "control reserve accounting wrong");
	require(queue.front().offset == 17 && queue.front().data == chat, "control evicted partially transmitted chat");
	queue.consume(chat->size() - 17);
	require(queue.front().data == control, "control was not retained after shedding");
	OutboundQueue tiny;
	auto byte = OutboundQueue::copy("x", 1);
	for (size_t i = 0; i < OutboundQueue::MAX_FRAMES; ++i) require(tiny.push(byte) == Result::Queued, "frame cap premature");
	require(tiny.push(byte) == Result::Overflow && tiny.stats().frames == OutboundQueue::MAX_FRAMES, "tiny packets bypassed queue memory bound");
}

static void fanoutReserveAndBounds()
{
	FanoutBudget budget;
	FanoutBudget::Source busy, second, quiet;
	const auto now = FanoutBudget::Clock::time_point{};
	for (unsigned i = 0; i < 4; ++i) require(budget.admit(busy, 128 * 1024, now), "sender fanout burst missing");
	require(!budget.admit(busy, 128 * 1024, now), "one sender exhausted whole fanout allowance");
	for (unsigned i = 0; i < 2; ++i) require(budget.admit(second, 128 * 1024, now), "bulk allowance incorrect");
	require(!budget.admit(second, 128 * 1024, now), "busy sender consumed quiet reserve");
	require(budget.admit(quiet, 128 * 1024, now), "quiet sender starved behind busy senders");
	require(budget.stats().quietReserve == 1, "quiet reserve not accounted");
	require(budget.admit(busy, 128 * 1024, now + 1s), "fanout allowance did not refill");
	FanoutBudget crowd;
	std::vector<FanoutBudget::Source> sources(200);
	for (auto &source : sources) crowd.admit(source, 200 * sizeof(Lobbies::PacketMessage), now);
	require(crowd.stats().dropped > 190 && crowd.stats().bytes <= 1280 * 1024, "many senders bypassed aggregate wire-byte budget");
}

static void receiveSliceFairness()
{
	SocketPair pair;
	Connection connection(pair.accepted, nullptr);
	ServerConnectionTestAccess::session(connection, "SliceTest");
	connection.onMessage = [](uint8_t, const std::string &) {};
	std::atomic_bool positionSeen{false};
	connection.onPosition = [&](uint32_t, uint32_t, uint8_t, Lobbies::BattleStatus, bool) { positionSeen.store(true); };
	connection.onDisconnect = [](const std::string &) {};
	connection.startThread();
	std::vector<char> batch;
	Lobbies::PacketMessage message{0, 0, "slice test"};
	for (unsigned i = 0; i < 200; ++i) {
		const auto data = reinterpret_cast<const char *>(&message); batch.insert(batch.end(), data, data + sizeof(message));
	}
	Lobbies::PacketPosition position{0, 1, 2, 0, Lobbies::BATTLE_STATUS_IDLE};
	const auto data = reinterpret_cast<const char *>(&position); batch.insert(batch.end(), data, data + sizeof(position));
	pair.peer.setBlocking(true);
	size_t sent = 0;
	require(pair.peer.send(batch.data(), batch.size(), sent) == sf::Socket::Done && sent == batch.size(), "slice test send failed");
	waitUntil([&] { return positionSeen.load() && connection.getNetworkSnapshot().receivedPackets == 201; });
	require(connection.getNetworkSnapshot().receiveSlices > 0, "receive work was not sliced");
	connection.kick("Finished"); connection.waitForClose();
}

static void controlFloodIsolation()
{
	LobbyFixture f;
	std::vector<char> batch;
	for (unsigned i = 0; i < 1000; ++i) {
		Lobbies::PacketMove move{0, static_cast<uint8_t>(i % 2)};
		const auto data = reinterpret_cast<const char *>(&move); batch.insert(batch.end(), data, data + sizeof(move));
	}
	f.p1.peer.setBlocking(true);
	size_t sent = 0;
	require(f.p1.peer.send(batch.data(), batch.size(), sent) == sf::Socket::Done && sent == batch.size(), "control flood send failed");
	waitUntil([&] { return !f.a->isConnected(); });
	require(f.a->getNetworkSnapshot().controlDropped == 1, "control flood ceiling missing");
	require(f.b->isConnected() && !f.b->isClosing(), "movement flood disconnected another player");
	ServerTestAccess::message(f.server, *f.b, "control flood survivor");
	require(f.b->getNetworkSnapshot().messages.accepted[0] == 1, "normal connection stopped after control flood");
}

static void asynchronousLogBackpressure()
{
	std::mutex mutex;
	std::condition_variable wake;
	bool release = false;
	std::vector<std::string> written;
	AsyncLog logger([&](const std::string &line) {
		std::unique_lock<std::mutex> lock(mutex);
		wake.wait(lock, [&] { return release; });
		written.push_back(line); return true;
	}, 4096);
	logger.push("seed");
	waitUntil([&] { return logger.stats().inFlightBytes != 0; });
	const auto begin = std::chrono::steady_clock::now();
	for (unsigned i = 0; i < 500; ++i) logger.push(std::string(100, 'n'));
	const bool bounded = std::chrono::steady_clock::now() - begin < 1s;
	const bool reportAccepted = logger.push("[REPORT] Test reported <unspecified player>: reason", AsyncLog::Priority::Critical);
	const bool legacyAccepted = logger.push("<Test>: *report reason");
	const auto state = logger.stats();
	bool overflowRefused = false;
	for (unsigned i = 0; i < 100; ++i)
		if (!logger.push(std::string(100, 'c'), AsyncLog::Priority::Critical)) overflowRefused = true;
	{
		std::lock_guard<std::mutex> lock(mutex); release = true;
	}
	wake.notify_all();
	require(logger.flush(5s), "logger did not drain after sink recovery");
	require(bounded && reportAccepted && legacyAccepted && overflowRefused, "slow log sink blocked producer or failed to report exhausted critical capacity");
	require(state.queuedBytes <= 4096 && state.droppedNormal > 0 && state.droppedCritical == 0, "log buffer not bounded/accounted");
	std::lock_guard<std::mutex> lock(mutex);
	require(std::find(written.begin(), written.end(), "[REPORT] Test reported <unspecified player>: reason\n") != written.end(), "new report log format changed");
	require(std::find(written.begin(), written.end(), "<Test>: *report reason\n") != written.end(), "legacy report log format changed");
}

static void asynchronousLogFailure()
{
	AsyncLog logger([](const std::string &) -> bool { throw std::runtime_error("sink unavailable"); }, 4096);
	logger.push("[REPORT] failure accounting", AsyncLog::Priority::Critical);
	require(logger.flush(5s), "failed sink wedged writer thread");
	require(logger.stats().sinkFailures == 1 && logger.stats().droppedCritical == 1, "critical log loss was silent");
}

static void orderedAuditLog()
{
	require(escapeLogField("name\r\n[forged]\t\x1b")=="name\\x0d\\x0a[forged]\\x09\\x1b",
		"untrusted field can inject audit lines or terminal control sequences");
	require(escapeLogField("\\x0a")=="\\x5cx0a","literal escape indistinguishable from an escaped control byte");
	std::vector<std::string> lines;
	AsyncLog logger([&](const std::string &line) { lines.push_back(line); return true; });
	const auto producer = std::this_thread::get_id();
	logger.push("join [audit-unavailable]", AsyncLog::Priority::Critical, [producer](std::string &line) {
		if (std::this_thread::get_id() != producer) line = "join [first-seen]\n";
	});
	logger.push("disconnect", AsyncLog::Priority::Critical);
	logger.push("join [audit-unavailable]", AsyncLog::Priority::Critical, [](std::string &) {
		throw std::runtime_error("registry unavailable");
	});
	require(logger.flush(5s), "audit log did not drain");
	require(lines == std::vector<std::string>{"join [first-seen]\n", "disconnect\n", "join [audit-unavailable]\n"},
		"audit did not run off the producer thread, changed event order, or discarded a failed audit");
	require(!logger.push("join",AsyncLog::Priority::Critical,{},4*1024*1024),
		"captured audit payload bypassed log byte limit");
	require(logger.stats().droppedCritical==1,"oversized audit payload loss not counted");
}

static void independentSlowReader()
{
	SocketPair slowPair, fastPair;
#ifdef SOKU_EPOLL_NETWORK
	auto reactor = std::make_shared<NetworkReactor>();
	auto slowOwner = std::make_shared<Connection>(slowPair.accepted, nullptr);
	auto fastOwner = std::make_shared<Connection>(fastPair.accepted, nullptr);
	auto &slow = *slowOwner, &fast = *fastOwner;
	slow.bindNetwork(reactor); fast.bindNetwork(reactor);
#else
	Connection slow(slowPair.accepted, nullptr), fast(fastPair.accepted, nullptr);
#endif
	slow.onDisconnect = fast.onDisconnect = [](const std::string &) {};
	slow.startThread(); fast.startThread();
	Lobbies::PacketMessage packet{0, 1, "slow reader framing"};
	const auto payload = OutboundQueue::copy(&packet, sizeof(packet));
	size_t received = 0;
	for (unsigned i = 0; i < 6000; ++i) {
		slow.sendShared(payload, OutboundQueue::Traffic::Chat);
		fast.sendShared(payload, OutboundQueue::Traffic::Chat);
		if (i % 16 != 15 && i != 5999) continue;
		const auto deadline = std::chrono::steady_clock::now() + 5s;
		const auto target = (i + 1) * sizeof(packet);
		while (received < target && std::chrono::steady_clock::now() < deadline) {
			char buffer[32768]; size_t count = 0;
			fastPair.peer.receive(buffer, sizeof(buffer), count); received += count;
			if (!count) std::this_thread::sleep_for(1ms);
		}
		require(received == target, "fast recipient stalled behind slow reader");
	}
	require(slow.getNetworkSnapshot().shedChat > 0 && slow.getNetworkSnapshot().peakQueuedBytes <= OutboundQueue::SOFT_BYTES,
		"slow reader did not shed bounded chat backlog");
	require(fast.getNetworkSnapshot().shedChat == 0 && !slow.isClosing() && !fast.isClosing(), "slow reader affected healthy connection");
	Lobbies::PacketBattleStatusUpdate marker{42, Lobbies::BATTLE_STATUS_IDLE};
	slow.send(&marker, sizeof(marker));
	std::vector<char> bytes;
	bool markerSeen = false;
	const auto deadline = std::chrono::steady_clock::now() + 10s;
	size_t parsed = 0;
	while (!markerSeen && std::chrono::steady_clock::now() < deadline) {
		char buffer[32768]; size_t count = 0;
		slowPair.peer.receive(buffer, sizeof(buffer), count); bytes.insert(bytes.end(), buffer, buffer + count);
		while (parsed < bytes.size()) {
			const auto opcode = static_cast<Lobbies::Opcode>(static_cast<unsigned char>(bytes[parsed]));
			const size_t frameSize = opcode == Lobbies::OPCODE_MESSAGE ? sizeof(packet) : sizeof(marker);
			require(opcode == Lobbies::OPCODE_MESSAGE || opcode == Lobbies::OPCODE_BATTLE_STATUS_UPDATE, "shedding corrupted TCP frame alignment");
			if (bytes.size() - parsed < frameSize) break;
			if (opcode == Lobbies::OPCODE_BATTLE_STATUS_UPDATE) markerSeen = true;
			parsed += frameSize;
		}
		if (!count) std::this_thread::sleep_for(1ms);
	}
	require(markerSeen, "control packet lost after slow-reader recovery");
	slow.kick("Finished"); fast.kick("Finished"); slow.waitForClose(); fast.waitForClose();
}

struct OwnerGate {
	std::shared_ptr<std::promise<void>> release = std::make_shared<std::promise<void>>();
	bool open = false;
	explicit OwnerGate(StateExecutor &executor, uint64_t source = 0) {
		auto entered = std::make_shared<std::promise<void>>();
		auto ready = entered->get_future();
		auto until = release->get_future().share();
		require(executor.post(source, 0, [entered, until] { entered->set_value(); until.wait(); }, true), "gate enqueue failed");
		require(ready.wait_for(5s) == std::future_status::ready, "gate did not start");
	}
	void unlock() { if (!open) { open = true; release->set_value(); } }
	~OwnerGate() { unlock(); }
};

static void joinBroadcastOrdering()
{
	Server server;
	SocketPair establishedPair, joiningPair;
	auto established = std::make_shared<Connection>(establishedPair.accepted, nullptr);
	auto joining = std::make_shared<Connection>(joiningPair.accepted, nullptr);
	ServerTestAccess::attach(server, established, "Established");
	ServerTestAccess::accept(server, joining);
	OwnerGate order(*ServerTestAccess::executor(server));
	std::thread broadcaster;
	try {
		unsigned char version[16]{};
		Lobbies::PacketHello hello{{}, version, "Joining", {}, {}};
		joiningPair.peer.setBlocking(true);
		size_t sent = 0;
		require(joiningPair.peer.send(&hello, sizeof(hello), sent) == sf::Socket::Done && sent == sizeof(hello), "join ordering HELLO failed");
		joiningPair.peer.setBlocking(false);
		waitUntil([&] { return joining->getNetworkSnapshot().receivedPackets >= 1; });
		broadcaster = std::thread([&] {
			for (unsigned i = 0; i < 100; ++i) ServerTestAccess::moveBroadcast(server, established->getId());
		});
		order.unlock();
		waitUntil([&] { return joining->isInit(); });
		broadcaster.join();
		ServerTestAccess::moveBroadcast(server, established->getId());
		waitUntil([&] { return joining->getNetworkSnapshot().queuedBytes == 0; });
		const auto expected = joining->getNetworkSnapshot().sentBytes;
		std::vector<char> received;
		const auto deadline = std::chrono::steady_clock::now() + 5s;
		while (received.size() < expected && std::chrono::steady_clock::now() < deadline) {
			char buffer[32768]; size_t count = 0;
			joiningPair.peer.receive(buffer, sizeof(buffer), count); received.insert(received.end(), buffer, buffer + count);
			if (!count) std::this_thread::sleep_for(1ms);
		}
		require(received.size() == expected && !received.empty() && received.front() == Lobbies::OPCODE_OLLEH, "broadcast preceded lobby handshake");
		bool playerKnown = false, moveSeen = false;
		for (size_t offset = 0; offset < received.size();) {
			const auto opcode = static_cast<Lobbies::Opcode>(static_cast<unsigned char>(received[offset]));
			size_t size = 0;
			switch (opcode) {
			case Lobbies::OPCODE_OLLEH: size = sizeof(Lobbies::PacketOlleh); break;
			case Lobbies::OPCODE_MESSAGE: size = sizeof(Lobbies::PacketMessage); break;
			case Lobbies::OPCODE_PLAYER_JOIN: size = sizeof(Lobbies::PacketPlayerJoin); break;
			case Lobbies::OPCODE_POSITION: size = sizeof(Lobbies::PacketPosition); break;
			case Lobbies::OPCODE_MOVE: size = sizeof(Lobbies::PacketMove); break;
			default: throw std::runtime_error("unexpected frame in join ordering test");
			}
			require(offset + size <= received.size(), "join stream truncated");
			if (opcode == Lobbies::OPCODE_PLAYER_JOIN && reinterpret_cast<const Lobbies::PacketPlayerJoin *>(received.data() + offset)->id == established->getId()) playerKnown = true;
			if (opcode == Lobbies::OPCODE_MOVE) { require(playerKnown, "move arrived before initial player snapshot"); moveSeen = true; }
			offset += size;
		}
		require(playerKnown && moveSeen, "ordering test did not cover initialization and later broadcast");
	} catch (...) {
		order.unlock();
		if (broadcaster.joinable()) broadcaster.join();
		ServerTestAccess::shutdown(server); throw;
	}
	ServerTestAccess::shutdown(server);
}


static void stateExecutorBounds()
{
	StateExecutor state({2, 16, 1, 1});
	std::vector<int> order;
	{
		OwnerGate gate(state, 1);
		require(state.post(2, 16, [&] { order.push_back(1); }), "normal task rejected");
		require(!state.post(2, 1, [] {}), "per-source/task bound ignored");
		require(!state.post(3, 17, [] {}), "byte bound ignored");
		require(state.post(3, 0, [&] { order.push_back(2); }, true), "cleanup reserve unavailable");
		require(!state.post(4, 0, [] {}, true), "reserved tasks unbounded");
	}
	state.invoke([&] { require(order == std::vector<int>({1, 2}), "reserved task overtook ingress"); });
	require(state.stats().backpressure >= 3 && state.stats().peak == 3, "owner bounds not observable");
	require(state.post(1, 0, [] { throw std::runtime_error("test"); }), "exception task rejected");
	state.invoke([] {});
	require(state.stats().failures == 1, "task exception killed owner or was not counted");
	bool rejected = false;
	try { state.requireOwner(); } catch (const std::logic_error &) { rejected = true; }
	require(rejected, "foreign owner not rejected");
	std::atomic<unsigned> drained{0};
	for (unsigned i = 0; i < 20; ++i) state.invoke([&] { ++drained; });
	state.stop();
	require(drained == 20 && !state.post(1, 0, [] {}), "shutdown failed to drain/reject tasks");
}

static void stateOwnerBackpressure()
{
	LobbyFixture f;
	auto state = ServerTestAccess::executor(f.server);
	{
		OwnerGate gate(*state, f.a->token());
		// Fill only this sender's share; its next complete frame must be retained.
		for (unsigned i = 0; i < 255; ++i)
			require(state->post(f.a->token(), 0, [] {}), "source quota smaller than expected");
		Lobbies::PacketMessage message{0, 0, "queued while owner busy"};
		size_t sent = 0;
		require(f.p1.peer.send(&message, sizeof(message), sent) == sf::Socket::Done && sent == sizeof(message), "backpressure test send failed");
		waitUntil([&] { return f.a->getNetworkSnapshot().ingressPauses > 0; });
		Lobbies::PacketMessage outgoing{0, 0, "transport remains live"};
		f.a->send(&outgoing, sizeof(outgoing));
		waitUntil([&] { return f.a->getNetworkSnapshot().sentBytes >= sizeof(outgoing); });
		require(!f.a->isClosing(), "bounded state backlog closed transport");
	}
	waitUntil([&] { return f.a->getNetworkSnapshot().stateApplied >= 1; });
	require(f.a->getNetworkSnapshot().messages.accepted[0] == 1, "retained frame lost or applied twice");
	require(ServerTestAccess::rejectsForeignOwner(f.server), "server state allowed foreign mutation");
}

static void stateSessionGenerations()
{
	LobbyFixture f;
	ServerTestAccess::match(f.server, *f.a, *f.b);
	auto oldMembership = ServerTestAccess::membership(f.server, *f.a);
	unsigned char version[16]{};
	Lobbies::PacketPlayerLeave leave{f.a->getId()};
	Lobbies::PacketHello hello{{}, version, "NewSession", {}, {}};
    // Each upgraded session requires a fresh proof; preserve leave/HELLO batching.
    for (unsigned i=0;i<2;++i) {
        std::vector<char> stream(sizeof(leave)+sizeof(hello));
        std::memcpy(stream.data(),&leave,sizeof(leave));
        std::memcpy(stream.data()+sizeof(leave),&hello,sizeof(hello));
        f.p1.peer.setBlocking(true); size_t sent=0;
        require(f.p1.peer.send(stream.data(),stream.size(),sent)==sf::Socket::Done && sent==stream.size(),"session send failed");
        f.p1.peer.setBlocking(false);
        waitUntil([&] { return f.a->session()==i+1 && f.a->isInit(); });
    }
	require(ServerTestAccess::players(f.server) == 2 && !oldMembership(), "stale membership survived rejoin");
	require(!f.a->getActiveMachine() && !f.b->getActiveMachine(), "rejoin retained machine seats");
	const auto before = f.a->getNetworkSnapshot().stateStale;
	const auto direction = f.a->getDir();
	Lobbies::PacketMove oldMove{f.a->getId(), static_cast<uint8_t>(direction ^ 1)};
	ServerTestAccess::owner(f.server, [&] {
		ServerConnectionTestAccess::apply(*f.a, OutboundQueue::copy(&oldMove, sizeof(oldMove)), 0);
	});
	require(f.a->getDir() == direction && f.a->getNetworkSnapshot().stateStale == before + 1,
		"stale event mutated a newer session");
}

static void stateIdReuse()
{
	LobbyFixture f;
	auto oldMembership = ServerTestAccess::membership(f.server, *f.a);
	const auto oldId = f.a->getId();
	const auto oldToken = f.a->token();
	f.a->kick("test ID reuse");
	waitUntil([&] { return !f.a->isConnected(); });
	ServerTestAccess::reap(f.server);
	SocketPair pair;
	auto replacement = std::make_shared<Connection>(pair.accepted, nullptr);
	ServerTestAccess::attach(f.server, replacement, "Replacement");
	require(replacement->getId() == oldId && replacement->token() != oldToken, "ID reuse test did not reuse wire ID");
	require(!oldMembership(), "old handle resolved disconnected or replacement player");
	require(ServerTestAccess::players(f.server) == 2, "ID reuse corrupted membership count");
}

static void stateCleanupOnce()
{
	LobbyFixture f;
	auto state = ServerTestAccess::executor(f.server);
	auto callbacks = std::make_shared<std::atomic<unsigned>>(0);
	ServerTestAccess::owner(f.server, [&] {
		auto original = f.a->onDisconnect;
		f.a->onDisconnect = [original, callbacks](const std::string &reason) { ++*callbacks; original(reason); };
	});
	{
		OwnerGate gate(*state);
		Lobbies::PacketMove move{f.a->getId(), 1};
		size_t sent = 0;
		require(f.p1.peer.send(&move, sizeof(move), sent) == sf::Socket::Done, "pending close send failed");
		waitUntil([&] { return f.a->getNetworkSnapshot().receivedPackets >= 1; });
		f.a->kick("pending owner close");
		std::this_thread::sleep_for(20ms);
		require(f.a->isConnected(), "transport was reaped before owner cleanup");
	}
	f.a->waitForClose();
	require(*callbacks == 1 && ServerTestAccess::players(f.server) == 1, "cleanup was lost or duplicated");
	require(f.a->getNetworkSnapshot().stateStale >= 1, "queued event applied after close");
	// Prevent a callback holding references to a test local from outliving it.
	ServerTestAccess::owner(f.server, [&] { f.a->onDisconnect = {}; });
}

#ifdef SOKU_EPOLL_NETWORK
static void reactorIdleAndWake()
{
	LobbyFixture f;
	waitUntil([&] { return ServerTestAccess::network(f.server).active == 2; });
	std::this_thread::sleep_for(30ms);
	const auto before = ServerTestAccess::network(f.server);
	std::this_thread::sleep_for(150ms);
	const auto idle = ServerTestAccess::network(f.server);
	require(idle.steps - before.steps <= 2 && idle.waits - before.waits <= 2, "idle sockets are polled or continuously writable");
	Lobbies::PacketMessage packet{0, 0, "explicit wake"};
	f.a->send(&packet, sizeof(packet));
	waitUntil([&] { return f.a->getNetworkSnapshot().sentBytes >= sizeof(packet); });
	std::this_thread::sleep_for(30ms);
	const auto drained = ServerTestAccess::network(f.server);
	std::this_thread::sleep_for(100ms);
	require(ServerTestAccess::network(f.server).steps - drained.steps <= 2, "writable interest retained after drain");
}

static void reactorPauseAndCleanupReserve()
{
	LobbyFixture f;
	auto state = ServerTestAccess::executor(f.server);
	{
		OwnerGate gate(*state);
		for (unsigned i = 0; i < 8191; ++i) require(state->post(0, 0, [] {}), "normal queue fill failed");
		for (unsigned i = 0; i < 1024; ++i) require(state->post(0, 0, [] {}, true), "reserved queue fill failed");
		Lobbies::PacketMessage message{0, 0, "retained ingress"};
		size_t sent = 0;
		require(f.p1.peer.send(&message, sizeof(message), sent) == sf::Socket::Done, "full owner send failed");
		waitUntil([&] { return f.a->getNetworkSnapshot().ingressPauses > 0; });
		const auto before = ServerTestAccess::network(f.server);
		std::this_thread::sleep_for(80ms);
		require(ServerTestAccess::network(f.server).steps - before.steps <= 2, "paused ingress is repeatedly polled");
		f.a->kick("full cleanup reserve");
		std::this_thread::sleep_for(40ms);
		const auto closing = ServerTestAccess::network(f.server);
		std::this_thread::sleep_for(80ms);
		require(f.a->isConnected() && ServerTestAccess::network(f.server).steps - closing.steps <= 2,
			"cleanup was skipped or reserve exhaustion busy-looped");
	}
	f.a->waitForClose();
	require(ServerTestAccess::players(f.server) == 1 && !f.b->isClosing(), "capacity wake lost cleanup or affected other player");
}

static void reactorReceiveDeadline()
{
	LobbyFixture f;
	ServerConnectionTestAccess::receiveIdle(*f.a, 125s);
	std::this_thread::sleep_for(40ms);
	require(!f.a->isClosing(), "epoll receive grace skipped");
	const auto before = ServerTestAccess::network(f.server);
	std::this_thread::sleep_for(40ms);
	require(ServerTestAccess::network(f.server).steps - before.steps <= 2, "receive grace deadline busy-looped");
	ServerConnectionTestAccess::receiveIdle(*f.a, 151s);
	waitUntil([&] { return !f.a->isConnected(); });
	require(f.a->getNetworkSnapshot().closeReason.find("Timed out") != std::string::npos, "reactor timeout did not close transport");
}

static void stateCapacityNotifications()
{
	StateExecutor state({2, 16, 1, 1});
	std::atomic<unsigned> notified{0};
	{
		OwnerGate gate(state, 1);
		require(!state.post(1, 1, [] {}), "source should be full");
		state.onSpace(1, 1, false, [&] { ++notified; });
		state.onSpace(1, 1, false, [&] { ++notified; });
		require(notified == 0, "space notice sent before source capacity recovered");
	}
	waitUntil([&] { return notified == 1; });
	state.onSpace(1, 1, false, [&] { ++notified; });
	require(notified == 2, "late capacity registration lost wake");
	state.stop();
}

static void reactorConnectionChurn()
{
	Server server;
	for (unsigned round = 0; round < 40; ++round) {
		SocketPair pair;
		auto c = std::make_shared<Connection>(pair.accepted, nullptr);
		ServerTestAccess::attach(server, c, "Churn");
		Lobbies::PacketMessage packet{0, 0, "wake before close"};
		c->send(&packet, sizeof(packet));
		pair.peer.disconnect();
		waitUntil([&] { return !c->isConnected(); });
		ServerTestAccess::reap(server);
	}
	waitUntil([&] { return ServerTestAccess::network(server).active == 0; });
	require(ServerTestAccess::players(server) == 0, "fd reuse left ghost membership");
	ServerTestAccess::shutdown(server);
}

static void reactorFragmentedFrames()
{
	Server server;
	SocketPair pair;
	auto c = std::make_shared<Connection>(pair.accepted, nullptr);
	ServerTestAccess::accept(server, c);
	unsigned char version[16]{};
	Lobbies::PacketHello hello{{}, version, "Fragmented", {}, {}};
	size_t sent = 0;
	require(pair.peer.send(&hello, 3, sent) == sf::Socket::Done && sent == 3, "fragment send failed");
	std::this_thread::sleep_for(30ms);
	require(!c->isInit() && !c->isClosing(), "partial HELLO was processed as a full frame");
	require(pair.peer.send(reinterpret_cast<const char *>(&hello) + 3, sizeof(hello) - 3, sent) == sf::Socket::Done,
		"HELLO suffix send failed");
	waitUntil([&] { return c->isInit(); });
	std::vector<char> bytes;
	for (unsigned i = 0; i < 25; ++i) {
		Lobbies::PacketMove move{c->getId(), static_cast<uint8_t>(i % 4)};
		const auto *data = reinterpret_cast<const char *>(&move);
		bytes.insert(bytes.end(), data, data + sizeof(move));
	}
	require(pair.peer.send(bytes.data(), bytes.size(), sent) == sf::Socket::Done, "buffered moves send failed");
	waitUntil([&] { return c->getNetworkSnapshot().stateApplied >= 26; });
	require(c->getDir() == 0 && c->getNetworkSnapshot().receiveSlices >= 3,
		"buffered frames were lost or applied out of order without another socket event");
	ServerTestAccess::shutdown(server);
}
#endif

static int networkBenchmark()
{
#ifndef _WIN32
	Server server;
	std::vector<std::unique_ptr<SocketPair>> pairs;
	std::vector<std::shared_ptr<Connection>> connections;
	for (unsigned i = 0; i < 200; ++i) {
		pairs.emplace_back(std::make_unique<SocketPair>());
		auto c = std::make_shared<Connection>(pairs.back()->accepted, nullptr);
		ServerTestAccess::attach(server, c, "Bench" + std::to_string(i));
		connections.push_back(c);
	}
	std::this_thread::sleep_for(200ms);
	auto threads = [] {
		unsigned count = 0;
		if (auto *directory = opendir("/proc/self/task")) {
			while (auto *entry = readdir(directory)) if (entry->d_name[0] != '.') ++count;
			closedir(directory);
		}
		return count;
	};
	for (unsigned mode = 0; mode < 3; ++mode) {
		const auto started = std::chrono::steady_clock::now();
		const auto cpu = std::clock();
		rusage before{}, after{}; getrusage(RUSAGE_SELF, &before);
		auto next = started;
		while (std::chrono::steady_clock::now() - started < 3s) {
			if (mode && std::chrono::steady_clock::now() >= next) {
				next += 1s;
				for (size_t i = 0; i < pairs.size(); ++i) {
					Lobbies::PacketPing ping;
					size_t sent = 0; pairs[i]->peer.send(&ping, sizeof(ping), sent);
				}
				if (mode == 2) {
					Lobbies::PacketMessage msg{0, 0, "benchmark 50 messages/s"};
					for (unsigned i = 0; i < 50; ++i) { size_t sent = 0; pairs[0]->peer.send(&msg, sizeof(msg), sent); }
				}
			}
			if (mode) for (auto &pair : pairs) {
				char buffer[32768]; size_t count = 0;
				pair->peer.receive(buffer, sizeof(buffer), count);
			}
			std::this_thread::sleep_for(10ms);
		}
		const auto cpuMs = (std::clock() - cpu) * 1000.0 / CLOCKS_PER_SEC;
		const auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
		getrusage(RUSAGE_SELF, &after);
		std::cout << "BENCH mode=" << (mode == 0 ? "idle" : mode == 1 ? "heartbeat" : "flood")
			<< " clients=200 cpu_ms=" << cpuMs << " wall_ms=" << wallMs << " one_core_percent=" << cpuMs * 100 / wallMs
			<< " threads=" << threads() << " context_switches=" << after.ru_nvcsw + after.ru_nivcsw - before.ru_nvcsw - before.ru_nivcsw << std::endl;
	}
	ServerTestAccess::shutdown(server);
#endif
	return 0;
}

static int logPipeChild()
{
#ifndef _WIN32
	const auto flags = fcntl(STDOUT_FILENO, F_GETFL);
#endif
	{
		AsyncLog logger;
#ifndef _WIN32
		require(fcntl(STDOUT_FILENO, F_GETFL) == flags, "logger changed stdout flags");
#endif
		const auto begin = std::chrono::steady_clock::now();
		for (unsigned i = 0; i < 25000; ++i) logger.push(std::string(512, 'p'));
		require(std::chrono::steady_clock::now() - begin < 3s, "blocked stdout stalled log producers");
		require(logger.stats().queuedBytes <= 4 * 1024 * 1024, "blocked stdout grew unbounded memory");
	}
	std::cerr << "log pipe child completed" << std::endl;
	return 0;
}

static void fireworksControls()
{
    Server server;
    require(ServerTestAccess::fireworksAdminOnly(),"fireworks exposed to ordinary users");
    { LobbyFixture clients;
      require(!clients.a->fireworksCapable,"feature enabled before negotiation");
      ServerTestAccess::message(clients.server,*clients.a,"/__fwcap");
      require(clients.a->fireworksCapable && !clients.b->fireworksCapable,"capability leaked to an older client");
    }

    auto before=ServerTestAccess::fireworksState(server);
    require(before.serial==0 && !before.active(100),"fireworks enabled by default");
    ServerTestAccess::fireworks(server,{"start","2","30"});
    auto current=ServerTestAccess::fireworksState(server);
    require(current.serial==1 && current.end-current.start==30000,"start command bounds lost");
    require(!current.active(current.start-1) && current.active(current.start) && !current.active(current.end),"show boundary invalid");
    FireworksControl::State parsed;
    require(FireworksControl::State::parse(current.encode(),parsed) && parsed.start==current.start,"late join state does not roundtrip");
    require(!FireworksControl::State::parse("FW1 1 1000 86401001",parsed),"unbounded show accepted");
    ServerTestAccess::fireworks(server,{"start","x","30"});
    require(ServerTestAccess::fireworksState(server).serial==1,"invalid command changed live show");
    ServerTestAccess::fireworks(server,{"stop"});
    current=ServerTestAccess::fireworksState(server);
    require(current.serial==2 && current.start==0 && current.end==0,"stop failed");
    ServerTestAccess::fireworks(server,{"status"});
    require(ServerTestAccess::fireworksState(server).serial==2,"status changed live show");
    for(const auto &args : std::vector<std::vector<std::string>>{{"start","2h"},{"start","10","2h"}}) {
        ServerTestAccess::fireworks(server,args);
        current=ServerTestAccess::fireworksState(server);
        require(current.end-current.start==7200000 &&
            FireworksControl::State::parse(current.encode(),parsed),"hour-long show did not roundtrip");
    }
    ServerTestAccess::fireworks(server,{"start","25h"});
    require(ServerTestAccess::fireworksState(server).serial==current.serial,"out of range hours changed live show");
}

int main(int argc, char **argv)
{
    LobbyNetwork::Quality quality;
    require(quality.grade()==0,"quality should be unknown before first reply");
    for (unsigned ms:{24u,30u,25u,28u,26u,27u}) quality.add(ms);
    require(quality.grade()==1,"stable low RTT should be green");
    quality.add(35);
    require(quality.grade()==2,"moderate RTT variation should be yellow");
    quality.add(55);
    require(quality.grade()==3,"large RTT variation should be red");
    quality.add(3000);
    for (int i=0;i<5;++i) quality.add(25);
    require(quality.grade()==3,"recent timeout should remain red");
    quality.add(25);
    require(quality.grade()==1,"quality should recover when old samples expire");
    LobbyNetwork::Quality distant;
    for (unsigned ms:{230u,235u,228u,232u,234u,231u}) distant.add(ms);
    require(distant.grade()==1,"stable high RTT should still be green");
    LobbyNetwork::DisplayGrade display;
    const auto t=LobbyNetwork::DisplayGrade::Clock::now();
    require(display.update(1,t,1)==1 && display.update(3,t+1s,3)==1,"one bad sample must not downgrade");
    require(display.update(3,t+2s,1)==1,"one spike must not count twice");
    require(display.update(3,t+11s,1)==1 && display.update(3,t+12s,3)==1,"old spike must expire");
    require(display.update(1,t+16s,1)==1 && display.update(3,t+22s,3)==3,"two spikes within ten seconds must downgrade");
    require(display.update(1,t+23s,1)==3 && display.update(2,t+42s,2)==3,"recovery happened too early");
    require(display.update(3,t+43s,3)==3 && display.update(1,t+44s,1)==3,"bad check must restart recovery");
    require(display.update(2,t+55s,2)==3 && display.update(1,t+64s,1)==2,"recovery must use worst grade in the window");
    require(display.update(1,t+84s,1)==1,"continuous good samples must recover to green");

	if (argc == 2 && std::string(argv[1]) == "--log-pipe-child") return logPipeChild();
	if (argc == 2 && std::string(argv[1]) == "--network-benchmark") return networkBenchmark();
	const std::vector<std::pair<const char *, std::function<void()>>> tests = {
		{"notice board file, late join, refresh, withdrawal and legacy compatibility", noticeBoardUpdates},
        {"fireworks administrator commands, timeline bounds and late join state",fireworksControls},
		{"chat opponent notices use the two battle seats", chatOpponentUsesBattleSeats},
		{"network grade deltas, sign-on snapshot and compatibility refresh", networkGradePublication},
		{"server idle clock, internal messages and report isolation", authoritativeIdle},
		{"failed entry, waiting seat and match protection", seatAndMatchProtection},
		{"direct play protection and spectator exclusion", directPlayProtection},
		{"lobby socket replacement during play and return", rejoinDuringPlay},
		{"detached recovery and renewal", detachedRecovery}, {"lease expiry", leaseExpiry},
		{"host disconnect and explicit detached leave", hostDisconnectAndLeave}, {"explicit room close", explicitRoomClose},
		{"spectator counting and waiting exemption", spectatorAndWaiting}, {"interval validation and stop", intervalAndStop},
		{"stop during in-flight check", stopDuringCheck}, {"concurrent close", closeOnce}, {"partial sends and backpressure", queuedBackpressure},
		{"send queue limit", queueLimit}, {"receive timeout grace", receiveGrace}, {"name and session reset", nameAndSessionReset},
		{"HELLO/leave/HELLO protocol compatibility", lobbyRejoinProtocol},
		{"admission refill and connection isolation", admissionRefillAndIsolation},
		{"private, report and blacklist admission classes", admissionCommandClasses},
		{"hard message and blacklist sync bounds", admissionHardBounds},
		{"50 messages/s fanout model", sustainedSpamModel}, {"bounded packet message field", boundedMessageField},
		{"chat flood leaves heartbeat and machine control live", spamDoesNotStarveControl},
		{"200-player crowd isolates flood source", crowdedLobbyIsolation},
		{"admin connection diagnostic and filtering", connectionDiagnostics},
		{"shared payload, coalescing barriers and pinned frames", outboundSharingAndBarriers},
		{"control reserve, chat shedding and frame cap", outboundControlReserve},
		{"aggregate fanout and quiet-sender reserve", fanoutReserveAndBounds},
		{"budgeted receive slices preserve buffered packets", receiveSliceFairness},
		{"non-chat control flood source isolation", controlFloodIsolation},
		{"asynchronous log backpressure and moderation formats", asynchronousLogBackpressure},
		{"log sink failure accounting", asynchronousLogFailure},
		{"ordered background join audit and fallback", orderedAuditLog},
		{"independent slow reader and TCP frame integrity", independentSlowReader},
		{"concurrent HELLO and broadcast ordering", joinBroadcastOrdering},
		{"bounded owner FIFO, exceptions and shutdown", stateExecutorBounds},
		{"state backpressure preserves transport progress", stateOwnerBackpressure},
		{"pipelined session generations and stale membership", stateSessionGenerations},
		{"wire ID reuse cannot resolve old participants", stateIdReuse},
		{"owner cleanup is deferred and exactly once", stateCleanupOnce}
#ifdef SOKU_EPOLL_NETWORK
		, {"epoll idle sleep, output wake and writable removal", reactorIdleAndWake}
		, {"epoll ingress pause and full cleanup reserve", reactorPauseAndCleanupReserve}
		, {"epoll receive timeout and grace deadlines", reactorReceiveDeadline}
		, {"race-free deduplicated capacity notification", stateCapacityNotifications}
		, {"epoll descriptor churn and stale token isolation", reactorConnectionChurn}
		, {"epoll fragmented HELLO and buffered frame continuation", reactorFragmentedFrames}
#endif
	};
	spectatorEndpointCompatibility();
	std::cout << "PASS spectator endpoint negotiation, ownership, policy and stale reports" << std::endl;
	for (const auto &test : tests) {
		try { test.second(); std::cout << "PASS " << test.first << std::endl; }
		catch (const std::exception &error) { std::cerr << "FAIL " << test.first << ": " << error.what() << std::endl; return 1; }
	}
	std::cout << tests.size() << " server regression scenarios passed" << std::endl;
}
