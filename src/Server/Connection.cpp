//
// Created by PinkySmile on 01/10/2022.
//

#include <iostream>
#include <mutex>
#ifndef _LOBBYNOLOG
extern std::mutex logMutex;
#endif
#include <cstring>
#include <algorithm>
#include "Connection.hpp"
#include "ShortLobbyMessage.hpp"
#include "AsyncLog.hpp"

namespace {
	std::atomic<uint64_t> nextConnectionToken{1};
	constexpr auto RECEIVE_TIMEOUT = std::chrono::seconds(120);
	constexpr auto RECEIVE_GRACE = std::chrono::seconds(30);
	constexpr auto SEND_STALL_TIMEOUT = std::chrono::seconds(60);
	constexpr auto MATCH_LEASE = std::chrono::hours(3);
	constexpr auto NON_PLAYING_CONFIRMATION = std::chrono::seconds(10);
	int64_t steadyMilliseconds()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}
}


void Connection::_netLoop()
{
	char buffer[sizeof(Lobbies::Packet) * 6];
	size_t recvSize = 0;
	bool graceLogged = false;
	bool bufferedWork = false;
	int64_t ingressPausedAt = 0, receivePauseCreditMs = 0;
	_socket->setBlocking(false);
	while (_connected.load()) {
		if (_closing.load()) {
			if (_finishClose()) return;
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
			continue;
		}
		std::string sendFailure;
		if (!_flushSends(sendFailure)) {
			_requestClose(" has disconnected", {}, sendFailure);
			continue;
		}
		size_t received = 0;
		// Finish a budgeted slice from the existing buffer before reading again.
		auto status = bufferedWork ? sf::Socket::Done : _socket->receive(buffer + recvSize, sizeof(buffer) - recvSize, received);
		bufferedWork = false;
		recvSize += received;
		if (received) {
			_receivedBytes.fetch_add(received);
			_lastReceiveMs.store(steadyMilliseconds());
			receivePauseCreditMs = 0;
			graceLogged = false;
		}
		if (status == sf::Socket::NotReady) {
			// Time when we deliberately stopped reading is not peer silence.
			auto idleMs = steadyMilliseconds() - _lastReceiveMs.load() - receivePauseCreditMs;
			if (!graceLogged && idleMs >= std::chrono::duration_cast<std::chrono::milliseconds>(RECEIVE_TIMEOUT).count()) {
				graceLogged = true;
#if !defined(_LOBBYNOLOG) || defined(_DEBUG)
				debugLogLine() << "[connection-timeout-grace] id=" << _id << " token=" << _token << " rxIdleMs=" << idleMs << " grace=30s" << std::endl;
#endif
			}
			if (idleMs >= std::chrono::duration_cast<std::chrono::milliseconds>(RECEIVE_TIMEOUT + RECEIVE_GRACE).count())
				kick("Timed out");
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
			continue;
		}
		if (status == sf::Socket::Disconnected) {
			_requestClose(" has disconnected");
			continue;
		}
		if (status == sf::Socket::Error) {
			kick("Socket error");
			continue;
		}
		const size_t total = recvSize;
		const auto sliceDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
		unsigned handledPackets = 0;
		while (recvSize && !_closing.load()) {
			const auto before = recvSize;
			const auto started = std::chrono::steady_clock::now();
			const bool handled = _routePacket(*reinterpret_cast<Lobbies::Packet *>(buffer + total - recvSize), recvSize);
			const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
			auto previous = _maxHandlerUs.load();
			while (elapsed > previous && !_maxHandlerUs.compare_exchange_weak(previous, elapsed)) {}
			if (recvSize < before) _receivedPackets.fetch_add(1);
			if (!handled || recvSize == before) break;
			if (++handledPackets >= 8 || std::chrono::steady_clock::now() >= sliceDeadline) {
				bufferedWork = recvSize != 0;
				_receiveSlices.fetch_add(1);
				break;
			}
		}
		memmove(buffer, buffer + total - recvSize, recvSize);
		if (_pendingInbound) {
			if (!ingressPausedAt) ingressPausedAt = steadyMilliseconds();
			bufferedWork = true;
			_ingressPauses.fetch_add(1);
			std::this_thread::sleep_for(std::chrono::milliseconds(2));
		} else {
			if (ingressPausedAt) {
				receivePauseCreditMs += steadyMilliseconds() - ingressPausedAt;
				ingressPausedAt = 0;
			}
			if (bufferedWork) std::this_thread::yield();
		}
	}
}

void Connection::_wakeNetwork()
{
#ifdef __linux__
	if (_reactor) _reactor->wake(_token);
#endif
}

void Connection::_waitForStateSpace(size_t bytes, bool reserved)
{
#ifdef __linux__
	if (_reactor) {
		const std::weak_ptr<NetworkReactor> reactor = _reactor;
		const auto token = _token;
		_state->onSpace(token, bytes, reserved, [reactor, token] { if (auto r = reactor.lock()) r->wake(token); });
	}
#endif
}

#ifdef __linux__
void Connection::_transportFinished()
{
	std::lock_guard<std::mutex> lock(_transportMutex);
	_reactorDone = true; _transportClosed.notify_all();
}

NetworkReactor::Interest Connection::_reactorStep(uint32_t events)
{
	using Clock = NetworkReactor::Clock;
	NetworkReactor::Interest interest;
	if (_closing.load()) {
		interest.read = false;
		if (_finishClose()) { interest.done = true; return interest; }
		if (!_closeDrained && _drainBeforeClose) {
			std::lock_guard<std::mutex> lock(_sendMutex);
			interest.write = !_outbound.empty();
			interest.deadline = _closeDrainDeadline;
		}
		return interest; // Cleanup completion/capacity notification wakes us.
	}
	std::string failure;
	if (!_flushSends(failure)) _requestClose(" has disconnected", {}, failure);
	if (!_closing.load() && (_bufferedWork || (events & (NetworkReactor::Read | NetworkReactor::Hangup)))) {
		size_t received = 0;
		const auto status = _bufferedWork ? sf::Socket::Done :
			_socket->receive(_receiveBuffer.data() + _bufferedBytes, _receiveBuffer.size() - _bufferedBytes, received);
		_bufferedWork = false;
		_bufferedBytes += received;
		if (received) {
			_receivedBytes.fetch_add(received); _lastReceiveMs.store(steadyMilliseconds());
			_receivePauseCreditMs = 0; _graceLogged = false;
		}
		if (status == sf::Socket::Disconnected) _requestClose(" has disconnected");
		else if (status == sf::Socket::Error) kick("Socket error");
		else if (status == sf::Socket::Done) {
			const auto total = _bufferedBytes;
			const auto deadline = Clock::now() + std::chrono::milliseconds(2);
			unsigned count = 0;
			while (_bufferedBytes && !_closing.load()) {
				const auto before = _bufferedBytes;
				const bool handled = _routePacket(*reinterpret_cast<const Lobbies::Packet *>(
					_receiveBuffer.data() + total - _bufferedBytes), _bufferedBytes);
				if (_bufferedBytes < before) ++_receivedPackets;
				if (!handled || _bufferedBytes == before) break;
				if (++count >= 8 || Clock::now() >= deadline) {
					_bufferedWork = _bufferedBytes != 0; ++_receiveSlices; break;
				}
			}
			std::memmove(_receiveBuffer.data(), _receiveBuffer.data() + total - _bufferedBytes, _bufferedBytes);
		}
		if (_pendingInbound) {
			if (!_ingressPausedAt) _ingressPausedAt = steadyMilliseconds();
			_bufferedWork = true; ++_ingressPauses;
			if (events & NetworkReactor::Hangup) _requestClose(" has disconnected");
		} else if (_ingressPausedAt) {
			_receivePauseCreditMs += steadyMilliseconds() - _ingressPausedAt; _ingressPausedAt = 0;
		}
		if (status == sf::Socket::NotReady && (events & NetworkReactor::Hangup))
			_requestClose(" has disconnected");
	}
	if (!_pendingInbound && !_closing.load()) {
		const auto idle = steadyMilliseconds() - _lastReceiveMs.load() - _receivePauseCreditMs;
		if (!_graceLogged && idle >= 120000) {
			_graceLogged = true;
#if !defined(_LOBBYNOLOG) || defined(_DEBUG)
			debugLogLine() << "[connection-timeout-grace] id=" << _id << " token=" << _token << " rxIdleMs=" << idle << " grace=30s";
#endif
		}
		if (idle >= 150000) kick("Timed out");
		interest.deadline = Clock::time_point(std::chrono::milliseconds(
			_lastReceiveMs.load() + _receivePauseCreditMs + (_graceLogged ? 150000 : 120000)));
	}
	if (_closing.load()) { interest.read = false; interest.immediate = true; return interest; }
	interest.read = !_pendingInbound;
	interest.immediate = _bufferedWork && !_pendingInbound;
	{
		std::lock_guard<std::mutex> lock(_sendMutex);
		interest.write = !_outbound.empty();
		if (interest.write) interest.deadline = (std::min)(interest.deadline, _sendLastProgress + SEND_STALL_TIMEOUT);
	}
	return interest;
}
#endif

Connection::Connection(std::unique_ptr<sf::TcpSocket> &socket, const char *password) :
	_password(password), _socket(std::move(socket)), _remoteIp(_socket->getRemoteAddress()),
	_remotePort(_socket->getRemotePort()), _token(nextConnectionToken.fetch_add(1))
{
	_lastReceiveMs.store(steadyMilliseconds());
}

Connection::~Connection()
{
	if (_netThread.joinable()) {
		_requestClose(" has disconnected");
		_netThread.join();
	}
#ifdef __linux__
	if (_reactorStarted) { _requestClose(" has disconnected"); waitForClose(); }
#endif
}

void Connection::_requestClose(const std::string &reason, const std::string &kickMessage, const std::string &transportFailure)
{
	std::lock_guard<std::mutex> lock(_sendMutex);
	if (_closing.load() || !_connected.load()) return;
	_closeReason = reason;
	_transportFailure = transportFailure;
	_drainBeforeClose = !kickMessage.empty();
	if (_drainBeforeClose) {
		Lobbies::PacketKicked packet{kickMessage};
		_outbound.discardUnstarted();
		if (_outbound.empty()) _sendLastProgress = std::chrono::steady_clock::now();
		_outbound.push(OutboundQueue::copy(&packet, sizeof(packet)));
	}
	_closing.store(true);
	_wakeNetwork();
}

bool Connection::_finishClose()
{
	if (!_closeDrained) {
#if !defined(_LOBBYNOLOG) || defined(_DEBUG)
		const auto snapshot = getNetworkSnapshot();
#endif
		if (_drainBeforeClose) {
#ifdef __linux__
			if (_reactor) {
				if (_closeDrainDeadline == std::chrono::steady_clock::time_point{})
					_closeDrainDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
				std::string failure;
				const bool writable = _flushSends(failure);
				std::lock_guard<std::mutex> lock(_sendMutex);
				if (writable && !_outbound.empty() && std::chrono::steady_clock::now() < _closeDrainDeadline) return false;
			} else
#endif
			{
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
				while (std::chrono::steady_clock::now() < deadline) {
					std::string failure;
					if (!_flushSends(failure)) break;
					{ std::lock_guard<std::mutex> lock(_sendMutex); if (_outbound.empty()) break; }
					std::this_thread::sleep_for(std::chrono::milliseconds(2));
				}
			}
		}
#if !defined(_LOBBYNOLOG) || defined(_DEBUG)
		const auto activity = getAutoKickSnapshot();
		uint64_t messagesAccepted = 0, messagesDropped = 0;
		for (size_t i = 0; i < MessageAdmission::KIND_COUNT; ++i) {
			messagesAccepted += snapshot.messages.accepted[i];
			messagesDropped += snapshot.messages.dropped[i];
		}
		// Verbose transport diagnostics; normal join/disconnect logs stay enabled.
		const char *cause = snapshot.closeReason.find("Kicked for being inactive for ") != std::string::npos ? "inactive-auto-kick" :
			snapshot.transportFailure == "control-flood" ? "control-flood" :
			snapshot.closeReason.find("flood limit exceeded") != std::string::npos ? "message-flood" :
			snapshot.closeReason.find("Timed out") != std::string::npos ? "receive-timeout" :
			snapshot.transportFailure.find("send stalled") != std::string::npos ? "send-stall" :
			snapshot.transportFailure.find("send queue limit") != std::string::npos ? "send-queue-limit" :
			snapshot.transportFailure.find("socket send error") != std::string::npos ? "send-error" :
			snapshot.closeReason == " has disconnected" ? "peer-disconnected" : "requested-close";
		debugLogLine() << "[connection-close] id=" << _id << " token=" << _token << " cause=" << cause
			<< " rxIdle=" << snapshot.receiveIdle.count() << "s queued=" << snapshot.queuedBytes
			<< " sendStall=" << snapshot.sendStall.count() << "s match=" << activity.matchGeneration
			<< " rxBytes=" << snapshot.receivedBytes << " txBytes=" << snapshot.sentBytes
			<< " rxPackets=" << snapshot.receivedPackets << " queuePeak=" << snapshot.peakQueuedBytes
			<< " queueAgeMs=" << snapshot.oldestQueuedFor.count() << " handlerMaxUs=" << snapshot.maxHandlerTime.count()
			<< " msgAccepted=" << messagesAccepted << " msgDropped=" << messagesDropped
			<< " shedChat=" << snapshot.shedChat << " coalesced=" << snapshot.coalescedPosition
			<< " detached=" << activity.detachedMatchExempt << " state=" << activity.lastStateReason << std::endl;
#endif
		_closeDrained = true;
	}
	if (_state) {
		if (!_cleanupPosted) {
			const std::weak_ptr<Connection> weak = shared_from_this();
			const auto reason = getNetworkSnapshot().closeReason;
			_cleanupPosted = _state->post(_token, 0, [weak, reason] {
				if (const auto c = weak.lock()) {
					try { if (c->onDisconnect) c->onDisconnect(reason); }
					catch (const std::exception &e) { logLine(AsyncLog::Priority::Critical) << "[state-cleanup-error] token=" << c->_token << " error=" << e.what(); }
					catch (...) { logLine(AsyncLog::Priority::Critical) << "[state-cleanup-error] unknown exception"; }
					c->_init.store(false); c->_cleanupDone.store(true); c->_wakeNetwork();
				}
			}, true);
			if (!_cleanupPosted) {
				if (!_state->accepting()) _cleanupDone.store(true);
				else _waitForStateSpace(0, true);
			}
		}
		if (!_cleanupDone.load()) return false;
	} else {
		if (onDisconnect) onDisconnect(getNetworkSnapshot().closeReason);
	}
	_socket->disconnect();
	_init.store(false);
	// Publish disconnected only after cleanup; the server can now remove/join us.
	_connected.store(false);
	return true;
}

size_t Connection::_frameSize(Lobbies::Opcode opcode)
{
	switch (opcode) {
	case Lobbies::OPCODE_HELLO: return sizeof(Lobbies::PacketHello);
	case Lobbies::OPCODE_PLAYER_LEAVE: return sizeof(Lobbies::PacketPlayerLeave);
	case Lobbies::OPCODE_MOVE: return sizeof(Lobbies::PacketMove);
	case Lobbies::OPCODE_POSITION: return sizeof(Lobbies::PacketPosition);
	case Lobbies::OPCODE_GAME_REQUEST: return sizeof(Lobbies::PacketGameRequest);
	case Lobbies::OPCODE_GAME_START: return sizeof(Lobbies::PacketGameStart);
	case Lobbies::OPCODE_PING: return sizeof(Lobbies::PacketPing);
	case Lobbies::OPCODE_SETTINGS_UPDATE: return sizeof(Lobbies::PacketSettingsUpdate);
	case Lobbies::OPCODE_ARCADE_LEAVE: return sizeof(Lobbies::PacketArcadeLeave);
	case Lobbies::OPCODE_MESSAGE: return sizeof(Lobbies::PacketMessage);
	case Lobbies::OPCODE_BATTLE_STATUS_UPDATE: return sizeof(Lobbies::PacketBattleStatusUpdate);
	default: return 1; // Invalid client opcode: the owner emits the existing error.
	}
}

bool Connection::_routePacket(const Lobbies::Packet &packet, size_t &size)
{
	if (!_state) return _handlePacket(packet, size);
	const auto bytes = _frameSize(packet.opcode);
	if (size < bytes) {
		if (packet.opcode == Lobbies::OPCODE_HELLO && size >= 5 && packet.hello.modVersion != PROTOCOL_VERSION)
			kick(packet.hello.modVersion > PROTOCOL_VERSION ? "Outdated server!" : "You are running an old version of SokuLobbies! Please update your mod and try again.");
		return false;
	}
	if (!_pendingInbound) {
		if (!_allowControl(packet, size)) return false;
		_pendingInbound = OutboundQueue::copy(&packet, bytes);
	}
	const auto opcode = static_cast<Lobbies::Opcode>(static_cast<unsigned char>(_pendingInbound->front()));
	const bool hello = opcode == Lobbies::OPCODE_HELLO;
	const auto generation = _ingressSession + (hello && !_ingressInLobby ? 1 : 0);
	const std::weak_ptr<Connection> weak = shared_from_this();
	const auto data = _pendingInbound;
	if (!_state->post(_token, data->size(), [weak, data, generation] {
		if (const auto c = weak.lock()) c->_applyQueued(data, generation);
	})) {
		if (!_state->accepting()) _requestClose(" has disconnected", {}, "state executor stopped");
		else _waitForStateSpace(data->size());
		return false;
	}
	if (hello) { _ingressSession = generation; _ingressInLobby = true; }
	else if (opcode == Lobbies::OPCODE_PLAYER_LEAVE) _ingressInLobby = false;
	_pendingInbound.reset();
	size -= bytes;
	return true;
}

void Connection::_applyQueued(OutboundQueue::Payload data, uint64_t generation)
{
	_state->requireOwner();
	if (_closing.load() || !_connected.load()) { _stateStale.fetch_add(1); return; }
	Lobbies::Packet packet;
	std::memset(&packet, 0, sizeof(packet));
	std::memcpy(&packet, data->data(), data->size());
	if ((packet.opcode == Lobbies::OPCODE_HELLO) && generation > _session.load()) _session.store(generation);
	if (generation != _session.load()) { _stateStale.fetch_add(1); return; }
	const auto started = std::chrono::steady_clock::now();
	try {
		size_t available = data->size();
		_handlePacket(packet, available, true);
		_stateApplied.fetch_add(1);
	} catch (const std::exception &e) {
		logLine(AsyncLog::Priority::Critical) << "[state-packet-error] token=" << _token << " error=" << e.what();
		kick("Internal server error while processing packet");
	} catch (...) { kick("Internal server error while processing packet"); }
	const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
	auto previous = _maxHandlerUs.load();
	while (elapsed > previous && !_maxHandlerUs.compare_exchange_weak(previous, elapsed)) {}
}

void Connection::kick(const std::string &msg)
{
	_requestClose(" has been kicked: " + msg, msg);
}

void Connection::startThread()
{
#ifdef __linux__
	if (_reactor) {
		_socket->setBlocking(false);
		_reactorStarted = true;
		if (!_reactor->add(shared_from_this())) { _reactorStarted = false; throw std::runtime_error("Network reactor stopped"); }
		return;
	}
#endif
	_netThread = std::thread(&Connection::_netLoop, this);
}

void Connection::waitForClose()
{
#ifdef __linux__
	if (_reactorStarted) {
		std::unique_lock<std::mutex> lock(_transportMutex);
		_transportClosed.wait(lock, [&] { return _reactorDone; });
		return;
	}
#endif
	if (_netThread.joinable()) _netThread.join();
}

bool Connection::consumeLobbyMembership()
{
	return _init.exchange(false);
}

bool Connection::isClosing() const
{
	return _closing.load();
}

Connection::NetworkSnapshot Connection::getNetworkSnapshot() const
{
	NetworkSnapshot result;
	{
		std::lock_guard<std::mutex> lock(_sendMutex);
		result.receiveIdle = std::chrono::seconds((steadyMilliseconds() - _lastReceiveMs.load()) / 1000);
		const auto queue = _outbound.stats();
		result.queuedBytes = queue.bytes;
		result.queuedFrames = queue.frames;
		result.peakQueuedBytes = queue.peak;
		result.shedChat = queue.droppedChat;
		result.shedPosition = queue.droppedPosition;
		result.coalescedPosition = queue.coalescedPosition;
		if (!_outbound.empty()) {
			result.oldestQueuedFor = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - _outbound.front().enqueuedAt);
			result.sendStall = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - _sendLastProgress);
		}
		result.closing = _closing.load();
		result.closeReason = _closeReason;
		result.transportFailure = _transportFailure;
	}
	result.receivedBytes = _receivedBytes.load();
	result.sentBytes = _sentBytes.load();
	result.receivedPackets = _receivedPackets.load();
	result.maxHandlerTime = std::chrono::microseconds(_maxHandlerUs.load());
	result.receiveSlices = _receiveSlices.load();
	result.fanoutDropped = _fanoutDropped.load();
	result.controlDropped = _controlDropped.load();
	result.token = _token; result.session = _session.load();
	result.stateApplied = _stateApplied.load(); result.stateStale = _stateStale.load(); result.ingressPauses = _ingressPauses.load();
	{
		std::lock_guard<std::mutex> lock(_admissionMutex);
		result.messages = _messageAdmission.snapshot();
	}
	return result;
}

MessageAdmission::Decision Connection::admitMessage(const std::string &message)
{
	std::lock_guard<std::mutex> lock(_admissionMutex);
	return _messageAdmission.admit(message, sizeof(Lobbies::PacketMessage));
}

void Connection::setId(uint32_t id)
{
	_id = id;
}

void Connection::send(const void *packet, size_t size)
{
	if (size) sendShared(OutboundQueue::copy(packet, size));
}

bool Connection::noteFanoutDrop()
{
	_fanoutDropped.fetch_add(1);
	std::lock_guard<std::mutex> lock(_admissionMutex);
	return _messageAdmission.allowNotice();
}

void Connection::sendShared(OutboundQueue::Payload packet, OutboundQueue::Traffic traffic, uint64_t key)
{
	if (packet && _shortMessages.load()) {
		auto compact = Lobbies::shortenLobbyMessage(packet->data(), packet->size());
		if (!compact.empty())
			packet = std::make_shared<const std::vector<char>>(std::move(compact));
	}
	bool overflow;
	{
		std::lock_guard<std::mutex> lock(_sendMutex);
		if (!_connected.load() || _closing.load()) return;
		if (_outbound.empty()) _sendLastProgress = std::chrono::steady_clock::now();
		overflow = _outbound.push(std::move(packet), traffic, key) == OutboundQueue::Result::Overflow;
	}
	if (overflow) _requestClose(" has disconnected", {}, "send queue limit exceeded");
	else _wakeNetwork();
}

bool Connection::_flushSends(std::string &failure)
{
	size_t budget = 64u * 1024u;
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2);
	for (unsigned calls = 0; budget && calls < 64 && std::chrono::steady_clock::now() < deadline; ++calls) {
		OutboundQueue::Payload data;
		size_t offset;
		{
			std::lock_guard<std::mutex> lock(_sendMutex);
			if (_outbound.chatGapPending() && _init.load() && !_closing.load() && _outbound.stats().bytes < 64 * 1024 &&
				std::chrono::steady_clock::now() - _lastChatGapNotice >= std::chrono::seconds(5)) {
				Lobbies::PacketMessage notice{0xFFFF00, 0, "连接拥塞，部分聊天消息已省略。\nSome chat messages were omitted due to congestion."};
				if (_outbound.push(OutboundQueue::copy(&notice, sizeof(notice))) == OutboundQueue::Result::Queued) {
					_outbound.clearChatGap(); _lastChatGapNotice = std::chrono::steady_clock::now();
				}
			}
			if (_outbound.empty()) return true;
			auto &packet = _outbound.front();
			packet.started = true;
			data = packet.data; offset = packet.offset;
		}
		size_t sent = 0;
		// Only this thread writes the socket. Producers never wait on a socket
		// call while holding their broadcast or connection-list lock.
		const auto status = _socket->send(data->data() + offset, (std::min)(data->size() - offset, budget), sent);
		_sentBytes.fetch_add(sent);
		budget -= sent;
		{
			std::lock_guard<std::mutex> lock(_sendMutex);
			_outbound.consume(sent);
			if (sent) _sendLastProgress = std::chrono::steady_clock::now();
		}
		if (status == sf::Socket::Error || status == sf::Socket::Disconnected) {
			failure = "socket send error (status " + std::to_string(status) + ")";
			return false;
		}
		if (status == sf::Socket::NotReady || sent == 0) break;
	}
	std::lock_guard<std::mutex> lock(_sendMutex);
	if (!_outbound.empty() && std::chrono::steady_clock::now() - _sendLastProgress >= SEND_STALL_TIMEOUT) {
		failure = "send stalled for 60 seconds";
		return false;
	}
	return true;
}

uint32_t Connection::getId() const
{
	return this->_id;
}

bool Connection::isInit() const
{
	return this->_init;
}

const unsigned char *Connection::getVersionString() const
{
	return this->_versionString;
}

unsigned long long Connection::getUniqueId() const
{
	return this->_uniqueId;
}


std::string Connection::getName() const
{
	std::lock_guard<std::recursive_mutex> state(_stateMutex);
	return this->_name;
}

std::string Connection::getRealName() const
{
	std::lock_guard<std::recursive_mutex> state(_stateMutex);
	return this->_realName;
}

sf::Vector2<uint32_t> Connection::getPos() const
{
	std::lock_guard<std::recursive_mutex> state(_stateMutex);
	return this->_pos;
}

uint8_t Connection::getDir() const
{
	std::lock_guard<std::recursive_mutex> state(_stateMutex);
	return this->_dir;
}

Lobbies::BattleStatus Connection::getBattleStatus() const
{
	std::lock_guard<std::recursive_mutex> state(_stateMutex);
	return this->_battleStatus.load();
}

void Connection::setPlaying(bool spec)
{
	this->_battleStatus = spec ? Lobbies::BATTLE_STATUS_SPECTATING : Lobbies::BATTLE_STATUS_PLAYING;
}

std::optional<uint8_t> Connection::getActiveMachine() const
{
	std::lock_guard<std::mutex> lock(this->_activityMutex);
	return this->_machineId;
}

void Connection::setActiveMachine(uint8_t id)
{
	std::lock_guard<std::mutex> lock(this->_activityMutex);
	this->_machineId = id;
	this->_battleStatus = Lobbies::BATTLE_STATUS_WAITING;
}

Connection::Room Connection::getRoomInfo() const
{
	std::lock_guard<std::recursive_mutex> state(_stateMutex);
	return this->_room;
}

void Connection::setNotPlaying()
{
	std::lock_guard<std::mutex> lock(this->_activityMutex);
	this->_battleStatus = Lobbies::BATTLE_STATUS_IDLE;
	this->_machineId.reset();
	_lastPlayingReport = {};
	_updateDirectMatchLocked(std::chrono::steady_clock::now());
}

Lobbies::LobbySettings Connection::getSettings() const
{
	std::lock_guard<std::recursive_mutex> state(_stateMutex);
	return this->_settings;
}

Lobbies::PlayerCustomization Connection::getPlayer() const
{
	std::lock_guard<std::recursive_mutex> state(_stateMutex);
	return this->_player;
}

bool Connection::isConnected() const
{
	return this->_connected;
}

void Connection::markActive(const std::string &reason)
{
	std::lock_guard<std::mutex> lock(this->_activityMutex);

	this->_lastActivity = std::chrono::steady_clock::now();
	this->_lastActivityReason = reason;
}

// Host-list games have no arcade seat. Require both a recent PLAYING
// heartbeat and a fresh scene exemption. Neither signal alone is sufficient.
void Connection::_updateDirectMatchLocked(std::chrono::steady_clock::time_point now)
{
	const bool playing = !_machineId && !_autoKickMatchGeneration &&
		_lastPlayingReport != std::chrono::steady_clock::time_point{} &&
		now - _lastPlayingReport < IdleTracking::REPORT_LIFETIME &&
		_clientIdle.fresh(now) && _clientIdle.exempt;
	if (playing || _directMatch) {
		_lastActivity = now;
		_lastActivityReason = playing ? "host-list-playing" : "host-list-ended";
	}
	_directMatch = playing;
}

void Connection::reportClientIdle(uint64_t seconds, bool exempt)
{
	if (seconds > IdleTracking::MAX_IDLE_SECONDS || (exempt && seconds != 0)) return;
	std::lock_guard<std::mutex> lock(_activityMutex);
	const auto now = IdleTracking::Clock::now();
	_clientIdle.accept(seconds, exempt, now);
	_updateDirectMatchLocked(now);
	// Only a previously authorized, still leased match may use the scene
	// report to bridge an incorrect non-playing heartbeat after peer loss.
	if (exempt && _detachedMatchAutoKickExempt && _autoKickMatchGeneration &&
		now < _detachedMatchAutoKickExpiresAt) {
		_activeMatchAutoKickExempt = true;
		_nonPlayingSince = {};
	}
}

void Connection::_resetLobbyActivity()
{
	std::lock_guard<std::mutex> lock(_activityMutex);
	_lastActivity = _lastAutoKickStateChange = std::chrono::steady_clock::now();
	_clientIdle.reset();
	_lastPlayingReport = {};
	_directMatch = false;
	_battleSeatAutoKickExempt = _activeMatchAutoKickExempt = _detachedMatchAutoKickExempt = false;
	_autoKickMatchGeneration = 0;
	_detachedMatchAutoKickExpiresAt = _nonPlayingSince = {};
	_reportedBattleStatus = Lobbies::BATTLE_STATUS_IDLE;
	_battleStatus.store(Lobbies::BATTLE_STATUS_IDLE);
	_machineId.reset();
	_lastActivityReason = _lastAutoKickStateReason = "lobby-session-reset";
}

void Connection::setBattleSeatAutoKickExempt(bool exempt, const std::string &reason)
{
	std::lock_guard<std::mutex> lock(this->_activityMutex);

	if (this->_battleSeatAutoKickExempt == exempt)
		return;
	this->_battleSeatAutoKickExempt = exempt;
	this->_lastActivity = std::chrono::steady_clock::now();
	this->_lastAutoKickStateChange = this->_lastActivity;
	this->_lastActivityReason = reason;
	this->_lastAutoKickStateReason = reason;
}

void Connection::startAutoKickMatch(uint64_t generation)
{
	std::lock_guard<std::mutex> lock(this->_activityMutex);

	this->_activeMatchAutoKickExempt = true;
	this->_detachedMatchAutoKickExempt = false;
	this->_autoKickMatchGeneration = generation;
	this->_nonPlayingSince = {};
	this->_lastActivity = std::chrono::steady_clock::now();
	this->_lastAutoKickStateChange = this->_lastActivity;
	this->_lastActivityReason = "game-start";
	this->_lastAutoKickStateReason = "game-start";
}

void Connection::detachAutoKickMatch(const std::string &reason)
{
	std::lock_guard<std::mutex> lock(this->_activityMutex);

	if (!this->_autoKickMatchGeneration)
		return;
	this->_activeMatchAutoKickExempt = true;
	this->_detachedMatchAutoKickExempt = true;
	this->_detachedMatchAutoKickExpiresAt = std::chrono::steady_clock::now() + MATCH_LEASE;
	this->_nonPlayingSince = {};
	this->_lastAutoKickStateChange = std::chrono::steady_clock::now();
	this->_lastAutoKickStateReason = reason;
}

void Connection::clearAutoKickMatch(const std::string &reason, bool resetActivity)
{
	std::lock_guard<std::mutex> lock(this->_activityMutex);

	this->_activeMatchAutoKickExempt = false;
	this->_detachedMatchAutoKickExempt = false;
	this->_autoKickMatchGeneration = 0;
	this->_nonPlayingSince = {};
	this->_detachedMatchAutoKickExpiresAt = {};
	this->_lastAutoKickStateChange = std::chrono::steady_clock::now();
	this->_lastAutoKickStateReason = reason;
	if (resetActivity) {
		this->_lastActivity = this->_lastAutoKickStateChange;
		this->_lastActivityReason = reason;
	}
}

void Connection::updateAutoKickBattleStatus(Lobbies::BattleStatus status, uint64_t authorizedGeneration)
{
	std::lock_guard<std::mutex> lock(_activityMutex);
	const auto now = std::chrono::steady_clock::now();
	const auto previousStatus = _reportedBattleStatus;
	_reportedBattleStatus = status;
	_lastPlayingReport = status == Lobbies::BATTLE_STATUS_PLAYING ? now : IdleTracking::Clock::time_point{};
	_updateDirectMatchLocked(now);
	if (status == Lobbies::BATTLE_STATUS_PLAYING) {
		// A server-authorized match remains identifiable after its machine is
		// removed. Never authorize an unrelated player solely from PLAYING.
		if (!authorizedGeneration && _detachedMatchAutoKickExempt && _autoKickMatchGeneration &&
			now < _detachedMatchAutoKickExpiresAt)
			authorizedGeneration = _autoKickMatchGeneration;
		if (authorizedGeneration) {
			const bool sameDetachedMatch = _detachedMatchAutoKickExempt && _autoKickMatchGeneration == authorizedGeneration;
			if (!_activeMatchAutoKickExempt || _autoKickMatchGeneration != authorizedGeneration) {
				_lastActivity = _lastAutoKickStateChange = now;
				_lastActivityReason = _lastAutoKickStateReason = "reported-playing-repair";
			}
			_activeMatchAutoKickExempt = true;
			_autoKickMatchGeneration = authorizedGeneration;
			_detachedMatchAutoKickExempt = sameDetachedMatch;
			if (sameDetachedMatch) _detachedMatchAutoKickExpiresAt = now + MATCH_LEASE;
		}
		_nonPlayingSince = {};
		return;
	}
	if (_activeMatchAutoKickExempt) {
		// Position heartbeats can briefly disagree during scene transitions.
		// Require sustained non-playing reports before restarting inactivity.
		if (_nonPlayingSince == std::chrono::steady_clock::time_point{}) {
			_nonPlayingSince = now;
			_lastAutoKickStateChange = now;
			_lastAutoKickStateReason = "non-playing-pending";
		} else if (now - _nonPlayingSince >= NON_PLAYING_CONFIRMATION) {
			_activeMatchAutoKickExempt = false;
			_nonPlayingSince = {};
			_lastActivity = _lastAutoKickStateChange = now;
			_lastActivityReason = _lastAutoKickStateReason = "non-playing-confirmed";
			// Retain the detached authorization until explicit leave/new entry
			// or lease expiry, allowing a later valid PLAYING report to repair it.
		}
		return;
	}
	if (previousStatus != status) {
		_lastAutoKickStateChange = now;
		_lastAutoKickStateReason = "reported-status-change";
	}
}

Connection::AutoKickSnapshot Connection::getAutoKickSnapshot() const
{
	std::lock_guard<std::mutex> lock(_activityMutex);
	const auto now = std::chrono::steady_clock::now();
	AutoKickSnapshot result;
	auto activitySince = _lastActivity;
	if (_activeMatchAutoKickExempt && _detachedMatchAutoKickExempt && now >= _detachedMatchAutoKickExpiresAt)
		activitySince = (std::max)(activitySince, _detachedMatchAutoKickExpiresAt);
	result.inactiveFor = std::chrono::duration_cast<std::chrono::seconds>(now - activitySince);
	result.serverInactiveFor = result.inactiveFor;
	result.clientReportPresent = _clientIdle.present;
	result.clientReportFresh = _clientIdle.fresh(now);
	result.clientExempt = _clientIdle.exempt;
	result.directMatchExempt = _directMatch && result.clientReportFresh &&
		now - _lastPlayingReport < IdleTracking::REPORT_LIFETIME;
	result.clientReportedIdle = _clientIdle.reported;
	if (_clientIdle.present)
		result.clientReportAge = std::chrono::duration_cast<std::chrono::seconds>(now - _clientIdle.received);
	// Only accepted user input and server-confirmed transitions set activity.
	// A delayed duration must neither erase a newer event nor reset spectator time.
	result.stateAge = std::chrono::duration_cast<std::chrono::seconds>(now - _lastAutoKickStateChange);
	result.battleSeatExempt = _battleSeatAutoKickExempt;
	result.detachedContext = _detachedMatchAutoKickExempt && _autoKickMatchGeneration != 0;
	result.detachedMatchExempt = _detachedMatchAutoKickExempt && _activeMatchAutoKickExempt && now < _detachedMatchAutoKickExpiresAt;
	if (_detachedMatchAutoKickExempt && now < _detachedMatchAutoKickExpiresAt)
		result.detachedMatchRemaining = std::chrono::duration_cast<std::chrono::seconds>(_detachedMatchAutoKickExpiresAt - now);
	result.activeMatchExempt = _activeMatchAutoKickExempt &&
		(!_detachedMatchAutoKickExempt || now < _detachedMatchAutoKickExpiresAt);
	result.matchGeneration = _autoKickMatchGeneration;
	result.reportedStatus = _reportedBattleStatus;
	result.lastActivityReason = _lastActivityReason;
	result.lastStateReason = _lastAutoKickStateReason;
	result.nonPlayingPending = _nonPlayingSince != std::chrono::steady_clock::time_point{};
	if (result.nonPlayingPending)
		result.nonPlayingFor = std::chrono::duration_cast<std::chrono::seconds>(now - _nonPlayingSince);
	return result;
}

bool Connection::shouldAutoKick(std::chrono::steady_clock::duration timeout) const
{
	const auto snapshot = getAutoKickSnapshot();
	return !snapshot.exempt() && snapshot.inactiveFor >= timeout;
}

bool Connection::_allowControl(const Lobbies::Packet &packet, size_t available)
{
	size_t category, size;
	switch (packet.opcode) {
	case Lobbies::OPCODE_MOVE: category = 0; size = sizeof(packet.move); break;
	case Lobbies::OPCODE_POSITION: category = 1; size = sizeof(packet.position); break;
	case Lobbies::OPCODE_BATTLE_STATUS_UPDATE: category = 1; size = sizeof(packet.battleStatusUpdate); break;
	case Lobbies::OPCODE_GAME_REQUEST: category = 2; size = sizeof(packet.gameRequest); break;
	case Lobbies::OPCODE_GAME_START: category = 2; size = sizeof(packet.gameStart); break;
	case Lobbies::OPCODE_ARCADE_LEAVE: category = 2; size = sizeof(packet.arcadeLeave); break;
	case Lobbies::OPCODE_SETTINGS_UPDATE: category = 3; size = sizeof(packet.settingsUpdate); break;
	case Lobbies::OPCODE_HELLO: category = 4; size = sizeof(packet.hello); break;
	case Lobbies::OPCODE_PLAYER_LEAVE: category = 4; size = sizeof(packet.playerLeave); break;
	case Lobbies::OPCODE_PING: category = 5; size = sizeof(packet.ping); break;
	default: return true;
	}
	if (available < size) return true; // Incomplete frames do not consume allowance.
	auto &budget = _controlBudgets[category];
	if (budget.available(1, std::chrono::steady_clock::now())) { --budget.tokens; return true; }
	_controlDropped.fetch_add(1);
	_requestClose(" has been kicked: Control traffic flood limit exceeded.", "Control traffic flood limit exceeded. Please reconnect later.", "control-flood");
	return false;
}

bool Connection::_handlePacket(const Lobbies::Packet &packet, size_t &size, bool controlChecked)
{
	if (_state) _state->requireOwner();
	std::lock_guard<std::recursive_mutex> state(_stateMutex);
	if (!controlChecked && !_allowControl(packet, size)) return false;
#if !defined(_LOBBYNOLOG) || defined(_DEBUG)
	// Do not stringify a packet before its complete fixed-width frame exists.
	debugLogLine() << "[packet] peer=" << _remoteIp.toString() << ":" << _remotePort
		<< " id=" << _id << " token=" << _token << " buffered=" << size << " opcode=" << static_cast<unsigned>(packet.opcode);
#endif
	switch (packet.opcode) {
	case Lobbies::OPCODE_HELLO:
		return this->_handlePacket(packet.hello, size);
	case Lobbies::OPCODE_OLLEH:
		return this->_handlePacket(packet.olleh, size);
	case Lobbies::OPCODE_PLAYER_JOIN:
		return this->_handlePacket(packet.playerJoin, size);
	case Lobbies::OPCODE_PLAYER_LEAVE:
		return this->_handlePacket(packet.playerLeave, size);
	case Lobbies::OPCODE_KICKED:
		return this->_handlePacket(packet.kicked, size);
	case Lobbies::OPCODE_MOVE:
		return this->_handlePacket(packet.move, size);
	case Lobbies::OPCODE_POSITION:
		return this->_handlePacket(packet.position, size);
	case Lobbies::OPCODE_GAME_REQUEST:
		return this->_handlePacket(packet.gameRequest, size);
	case Lobbies::OPCODE_GAME_START:
		return this->_handlePacket(packet.gameStart, size);
	case Lobbies::OPCODE_PING:
		return this->_handlePacket(packet.ping, size);
	case Lobbies::OPCODE_PONG:
		return this->_handlePacket(packet.pong, size);
	case Lobbies::OPCODE_SETTINGS_UPDATE:
		return this->_handlePacket(packet.settingsUpdate, size);
	case Lobbies::OPCODE_ARCADE_ENGAGE:
		return this->_handlePacket(packet.arcadeEngage, size);
	case Lobbies::OPCODE_ARCADE_LEAVE:
		return this->_handlePacket(packet.arcadeLeave, size);
	case Lobbies::OPCODE_MESSAGE:
		return this->_handlePacket(packet.message, size);
	case Lobbies::OPCODE_IMPORTANT_MESSAGE:
		return this->_handlePacket(packet.importantMsg, size);
	case Lobbies::OPCODE_BATTLE_STATUS_UPDATE:
		return this->_handlePacket(packet.battleStatusUpdate, size);
	default:
		return this->kick("Protocol error: Invalid opcode " + std::to_string(packet.opcode)), false;
	}
}

bool Connection::_handlePacket(const Lobbies::PacketHello &packet, size_t &size)
{
	if (this->_init) {
		if (size < sizeof(packet))
			return false;
		size -= sizeof(packet);
		return true;
	}
	if (size < 5)
		return false;
	if (packet.modVersion > PROTOCOL_VERSION)
		return this->kick("Outdated server!"), false;
	if (packet.modVersion < PROTOCOL_VERSION)
		return this->kick("You are running an old version of SokuLobbies! Please update your mod and try again."), false;
	if (size < sizeof(packet))
		return false;
	size -= sizeof(packet);
	if (this->_password && strncmp(this->_password, packet.password, sizeof(packet.password)) != 0)
		return this->kick("Incorrect password"), false;
	memcpy(this->_versionString, packet.versionString, sizeof(packet.versionString));
	this->_uniqueId = packet.uniqueId;
	this->_soku2Infos = packet.soku2Info;

	char buffer[sizeof(packet.name) + 1];
	char invalidChars[] = {'\\', '/', ':', '*', '?', '\"', '<', '>', '|'};

	memset(buffer, 0, sizeof(buffer));
	strncpy(buffer, packet.name, sizeof(packet.name));
	for (auto c : invalidChars)
		if (strchr(buffer, c))
			return this->kick("Invalid name (contains " + std::string(&c, 1) + ")"), false;
	this->_resetLobbyActivity();
	this->_settings = packet.settings;
	this->_shortMessages = (packet.settings.hostPref & Lobbies::HOSTPREF_SHORT_MESSAGES) != 0;
	this->_settings.hostPref = static_cast<Lobbies::HostPreference>(
		this->_settings.hostPref & ~(Lobbies::HOSTPREF_SHORT_MESSAGES | Lobbies::HOSTPREF_MANSION_V2 | Lobbies::HOSTPREF_NOTICE_BOARD));
	this->_player = packet.custom;
	this->_realName = std::string(packet.name, strnlen(packet.name, sizeof(packet.name)));
	if (!this->onJoin(
		packet,
		this->_remoteIp.toString() + ":" + std::to_string(this->_remotePort),
		this->_name
	)) {
		if (!this->_closing.load()) this->kick("Unable to join lobby");
		return false;
	}
	// Lobby-list connections can stay open and send pings for a long time before
	// HELLO is sent. Inactivity tracking must start when the player actually joins.
	this->markActive("joined-lobby");
	this->_init = true;
	return true;
}

bool Connection::_handlePacket(const Lobbies::PacketOlleh &, size_t &)
{
	return this->kick("Protocol error: OPCODE_OLLEH unexpected"), false;
}

bool Connection::_handlePacket(const Lobbies::PacketPlayerJoin &, size_t &)
{
	return this->kick("Protocol error: OPCODE_PLAYER_JOIN unexpected"), false;
}

bool Connection::_handlePacket(const Lobbies::PacketPlayerLeave &packet, size_t &size)
{
	if (size < sizeof(packet))
		return false;
	size -= sizeof(packet);
	if (!this->_init) return true; // Duplicate leave is idempotent.
	this->onDisconnect(" has disconnected");
	this->_init = false;
	return true;
}

bool Connection::_handlePacket(const Lobbies::PacketKicked &, size_t &)
{
	return this->kick("Protocol error: OPCODE_KICKED unexpected"), false;
}

bool Connection::_handlePacket(const Lobbies::PacketMove &packet, size_t &size)
{
	if (!this->_init)
		return this->kick("Protocol error: Invalid handshake"), false;
	if (size < sizeof(packet))
		return false;
	size -= sizeof(packet);
	this->onMove(packet.dir, packet.dir != this->_dir);
	this->_dir = packet.dir;
	this->_posChanged = true;
	return true;
}

bool Connection::_handlePacket(const Lobbies::PacketPosition &packet, size_t &size)
{
	if (!this->_init)
		return this->kick("Protocol error: Invalid handshake"), false;
	if (size < sizeof(packet))
		return false;
	size -= sizeof(packet);
	this->onPosition(
		packet.x,
		packet.y,
		packet.dir,
		packet.status,
		this->_posChanged ||
			this->_pos.x != packet.x ||
			this->_pos.y != packet.y ||
			this->_battleStatus != packet.status ||
			this->_dir != packet.dir
	);
	this->_battleStatus = packet.status;
	this->_dir = packet.dir;
	this->_pos = {packet.x, packet.y};
	this->_posChanged = false;
	return true;
}

bool Connection::_handlePacket(const Lobbies::PacketGameRequest &packet, size_t &size)
{
	if (!this->_init)
		return this->kick("Protocol error: Invalid handshake"), false;
	if (size < sizeof(packet))
		return false;
	size -= sizeof(packet);
	this->onGameRequest(packet.consoleId);
	return true;
}

bool Connection::_handlePacket(const Lobbies::PacketGameStart &packet, size_t &size)
{
	if (!this->_init)
		return this->kick("Protocol error: Invalid handshake"), false;
	if (size < sizeof(packet))
		return false;
	/*logMutex.lock();
	logMutex.unlock();*/
	size -= sizeof(packet);
	this->_room.ip = std::string(packet.ip, strnlen(packet.ip, sizeof(packet.ip)));
	this->_room.port = packet.port;
	this->_room.ipv6 = std::string(packet.ipv6, strnlen(packet.ipv6, sizeof(packet.ipv6)));
	this->_room.port6 = packet.port6;
	this->onGameStart(this->_room);
	return true;
}

bool Connection::_handlePacket(const Lobbies::PacketPing &packet, size_t &size)
{
	if (size < sizeof(packet))
		return false;
	size -= sizeof(packet);

	auto lobby = this->onPing();
	Lobbies::PacketPong pong{lobby.name, lobby.maxPlayers, lobby.currentPlayers, this->_password};

	this->send(&pong, sizeof(pong));
	return true;
}

bool Connection::_handlePacket(const Lobbies::PacketPong &, size_t &)
{
	return this->kick("Protocol error: OPCODE_PONG unexpected"), false;
}

bool Connection::_handlePacket(const Lobbies::PacketSettingsUpdate &packet, size_t &size)
{
	if (!this->_init)
		return this->kick("Protocol error: Invalid handshake"), false;
	if (size < sizeof(packet))
		return false;
	size -= sizeof(packet);
	this->_settings = packet.settings;
	this->_player = packet.custom;
	this->onSettingsUpdate(packet);
	return true;
}

bool Connection::_handlePacket(const Lobbies::PacketArcadeEngage &, size_t &)
{
	return this->kick("Protocol error: OPCODE_ARCADE_ENGAGE unexpected"), false;
}

bool Connection::_handlePacket(const Lobbies::PacketArcadeLeave &packet, size_t &size)
{
	if (!this->_init)
		return this->kick("Protocol error: Invalid handshake"), false;
	if (size < sizeof(packet))
		return false;
	size -= sizeof(packet);
	this->onArcadeLeave();
	return true;
}

bool Connection::_handlePacket(const Lobbies::PacketMessage &packet, size_t &size)
{
	if (!this->_init)
		return this->kick("Protocol error: Invalid handshake"), false;
	if (size < sizeof(packet))
		return false;
	size -= sizeof(packet);
	// Packet strings are untrusted fixed-width fields, not necessarily terminated.
	this->onMessage(packet.channelId, std::string(packet.message, strnlen(packet.message, sizeof(packet.message))));
	return true;
}

bool Connection::_handlePacket(const Lobbies::PacketImportantMessage &, size_t &)
{
	return this->kick("Protocol error: OPCODE_IMPORTANT_MESSAGE unexpected"), false;
}

bool Connection::_handlePacket(const Lobbies::PacketBattleStatusUpdate &packet, size_t &size)
{
	if (!this->_init)
		return this->kick("Protocol error: Invalid handshake"), false;
	if (size < sizeof(packet))
		return false;
	size -= sizeof(packet);
	this->onBattleStatus(packet.newStatus);
	this->_battleStatus = packet.newStatus;
	return true;
}



sf::IpAddress Connection::getIp() const
{
	return _remoteIp;
}

void Connection::resetBlocklist()
{
	std::lock_guard<std::mutex> lock(this->_blocklistMutex);
	this->_blockedNames.clear();
	this->_blockedIps.clear();
	this->_blocklistReady = false;
}

void Connection::addBlockedName(const std::string &name)
{
	std::lock_guard<std::mutex> lock(this->_blocklistMutex);
	if (!name.empty() && name.size() <= 128 && this->_blockedNames.size() < 512)
		this->_blockedNames.insert(name);
}

void Connection::addBlockedIp(const std::string &ip)
{
	std::lock_guard<std::mutex> lock(this->_blocklistMutex);
	if (!ip.empty() && ip.size() <= 45 && this->_blockedIps.size() < 2048)
		this->_blockedIps.insert(ip);
}

void Connection::finishBlocklistSync()
{
	std::lock_guard<std::mutex> lock(this->_blocklistMutex);
	this->_blocklistReady = true;
}

bool Connection::supportsBlocklist() const
{
	std::lock_guard<std::mutex> lock(this->_blocklistMutex);
	return this->_blocklistReady;
}

bool Connection::blocksOpponent(const std::string &displayName, const std::string &realName, const std::string &ip) const
{
	std::lock_guard<std::mutex> lock(this->_blocklistMutex);
	return this->_blocklistReady && (
		this->_blockedNames.find(displayName) != this->_blockedNames.end() ||
		this->_blockedNames.find(realName) != this->_blockedNames.end() ||
		this->_blockedIps.find(ip) != this->_blockedIps.end()
	);
}

Lobbies::Soku2VersionInfo Connection::getSoku2Version() const
{
	return this->_soku2Infos;
}
