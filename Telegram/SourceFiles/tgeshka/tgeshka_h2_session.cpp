/*
This file is part of TGeshka, an unofficial client
based on Telegram Desktop (GPLv3).
*/
#include "tgeshka/tgeshka_h2_session.h"

#include <algorithm>
#include <random>
#include <utility>

namespace Tgeshka::H2 {
namespace {

constexpr auto kErrorBodyLimit = std::size_t(4096);
constexpr auto kMinRotate = 10;
constexpr auto kDefaultPing = 20;
constexpr auto kFinTimeout = 3.;
constexpr auto kDownTimeout = 120.;
constexpr auto kOpenRetryDelay = 1.;
constexpr auto kResumeDelayCap = 5.;
constexpr auto kUpDelayCap = 3.;

void Cancel(CancellablePtr &task) {
	if (const auto taken = std::exchange(task, nullptr)) {
		taken->cancel();
	}
}

[[nodiscard]] Session::Failure NetworkFailure(std::string text) {
	return { .kind = Session::Failure::Kind::Network, .text = std::move(text) };
}

[[nodiscard]] Session::Failure RefusedFailure(int status, const std::string &body) {
	auto result = Session::Failure{
		.kind = Session::Failure::Kind::Refused,
		.status = status,
	};
	if (const auto fields = ParseJsonObject(body)) {
		if (const auto i = fields->strings.find("error")
			; i != end(fields->strings)) {
			result.text = i->second;
		}
		if (const auto i = fields->numbers.find("code")
			; i != end(fields->numbers)) {
			result.code = int(i->second);
		}
	}
	return result;
}

[[nodiscard]] std::uint64_t RandomStart() {
	auto device = std::random_device();
	auto generator = std::mt19937_64(
		(std::uint64_t(device()) << 32) ^ device());
	return std::uniform_int_distribution<std::uint64_t>(
		1,
		std::uint64_t(1) << 50)(generator);
}

} // namespace

struct Session::Stream {
	int id = 0;
	bool resume = false;
	std::int64_t off = 0;
	double started = 0.;
	double lastFrame = 0.;
	CancellablePtr handle;
	FrameParser parser;
	std::string errorBody;
	bool gotHello = false;
	bool finished = false;
	CancellablePtr watchdog;
	CancellablePtr helloTimer;
};

std::string Session::Failure::describe() const {
	switch (kind) {
	case Kind::End:
		return "END " + std::to_string(code.value_or(0)) + " " + text;
	case Kind::Refused:
		return "HTTP " + std::to_string(status)
			+ (text.empty() ? std::string() : (" " + text))
			+ (code ? (" (" + std::to_string(*code) + ")") : std::string());
	case Kind::Network:
		return "network: " + text;
	case Kind::Protocol:
		return "protocol: " + text;
	}
	return text;
}

Session::Session(Config config, Http &http, Scheduler &scheduler)
: _config(std::move(config))
, _http(http)
, _scheduler(scheduler)
, _alive(std::make_shared<bool>(true))
, _up(_config.maxUpsInFlight)
// `r` only has to differ between requests: a random start keeps the
// addresses of different sessions and launches apart too.
, _requestCounter(RandomStart()) {
}

Session::~Session() {
	_alive = nullptr;
	if (!_closed) {
		_closed = true;
		teardown();
	}
}

template <typename Callback>
auto Session::guard(Callback callback) {
	return [weak = std::weak_ptr<bool>(_alive), callback](auto &&...args) {
		if (!weak.expired()) {
			callback(std::forward<decltype(args)>(args)...);
		}
	};
}

void Session::write(const std::uint8_t *data, std::size_t size) {
	if (_closed || !size) {
		return;
	}
	if (!_openStarted) {
		_initial.insert(end(_initial), data, data + size);
		if (!_openScheduled) {
			// The init and the first packet come in one write; whatever
			// else is written right away goes into the same open request.
			_openScheduled = true;
			_scheduler.schedule(0., guard([=, this] { openIfReady(); }));
		}
		return;
	}
	_up.enqueue(data, size);
	pumpUps();
}

void Session::openIfReady() {
	_openScheduled = false;
	if (_closed || _openStarted || _initial.size() < kInitSize) {
		return;
	}
	_openStarted = true;
	const auto count = std::min(_initial.size(), kClientData);
	_openFirst.assign(begin(_initial), begin(_initial) + count);
	if (_initial.size() > count) {
		_up.enqueue(_initial.data() + count, _initial.size() - count);
	}
	_initial = Bytes();
	_openStart = _scheduler.now();
	_counters.bytesUp += std::int64_t(count);
	startStream(false);
}

void Session::close(bool fin) {
	if (_closed) {
		return;
	}
	if (fin && !_sid.empty()) {
		_http.sendUp(
			request(kUpPath, { { "s", _sid }, { "fin", "1" } }, {}, kFinTimeout),
			[](std::optional<Response>, std::string) {});
	}
	_closed = true;
	teardown();
}

void Session::fail(Failure failure) {
	if (_closed) {
		return;
	}
	log("failed: " + failure.describe());
	_closed = true;
	teardown();
	if (onFailure) {
		onFailure(failure);
	}
}

void Session::teardown() {
	const auto streams = std::exchange(_streams, {});
	for (const auto &[id, stream] : streams) {
		finish(stream);
	}
	Cancel(_retryTimer);
	Cancel(_rotateTimer);
	Cancel(_ackTimer);
	_http.invalidate();
}

void Session::log(const std::string &text) {
	if (onLog) {
		onLog(text);
	}
}

Request Session::request(
		const char *path,
		std::vector<Field> query,
		std::vector<Field> extra,
		double timeout) {
	query.push_back({ "r", std::to_string(++_requestCounter) });
	auto headers = std::vector<Field>{
		{ "Authorization", "Bearer " + _config.token },
	};
	if (!_config.client.empty()) {
		headers.push_back({ kClientHeader, _config.client });
	}
	for (auto &field : extra) {
		headers.push_back(std::move(field));
	}
	return {
		.path = path,
		.query = std::move(query),
		.headers = std::move(headers),
		.timeout = timeout,
	};
}

void Session::startStream(bool resume) {
	if (_closed || (resume && _sid.empty())) {
		return;
	}
	const auto attempt = _down.beginAttempt();
	if (!attempt) {
		return;
	}
	const auto id = *attempt;
	auto query = std::vector<Field>();
	auto extra = std::vector<Field>();
	const auto off = _receiver.received();
	if (resume) {
		query.push_back({ "s", _sid });
		query.push_back({ "off", std::to_string(off) });
	} else {
		if (!_config.hint.empty()) {
			query.push_back({ "a", _config.hint });
		}
		extra = DataHeaders(_openFirst);
	}
	if (_config.pingMs) {
		query.push_back({ "ping", std::to_string(*_config.pingMs) });
	}
	const auto now = _scheduler.now();
	const auto stream = std::make_shared<Stream>();
	stream->id = id;
	stream->resume = resume;
	stream->off = resume ? off : 0;
	stream->started = now;
	_streams[id] = stream;

	const auto helloTimeout = resume
		? _config.resumeHelloTimeout
		: std::max(1., _openStart + _config.openTimeout - now);
	const auto weak = std::weak_ptr<Stream>(stream);
	stream->helloTimer = _scheduler.schedule(helloTimeout, guard([=, this] {
		const auto strong = weak.lock();
		if (!strong || strong->finished) {
			return;
		}
		log("stream " + std::to_string(id) + ": no HELLO in "
			+ std::to_string(int(helloTimeout)) + " s");
		finish(strong);
		attemptFailed(strong, 0, {}, "no HELLO");
	}));
	log(resume
		? ("stream " + std::to_string(id) + ": resume from "
			+ std::to_string(off))
		: ("stream " + std::to_string(id) + ": open"));
	auto events = DownEvents{
		.data = guard([=, this](
				int status,
				const std::uint8_t *data,
				std::size_t size) {
			downData(id, status, data, size);
		}),
		.ended = guard([=, this](int status, const std::string &error) {
			downEnded(id, status, error);
		}),
	};
	stream->handle = _http.openDown(
		request(kDownPath, std::move(query), std::move(extra), kDownTimeout),
		std::move(events));
}

void Session::finish(const std::shared_ptr<Stream> &stream) {
	stream->finished = true;
	Cancel(stream->watchdog);
	Cancel(stream->helloTimer);
	Cancel(stream->handle);
	_streams.erase(stream->id);
}

void Session::downData(
		int id,
		int status,
		const std::uint8_t *data,
		std::size_t size) {
	const auto i = _streams.find(id);
	if (_closed || i == end(_streams) || i->second->finished) {
		return;
	}
	const auto stream = i->second;
	if (status != 200) {
		const auto left = kErrorBodyLimit - std::min(
			stream->errorBody.size(),
			kErrorBodyLimit);
		stream->errorBody.append(
			reinterpret_cast<const char*>(data),
			std::min(size, left));
		return;
	}
	stream->parser.append(data, size);
	auto frame = Frame();
	while (!_closed && !stream->finished) {
		const auto result = stream->parser.next(frame);
		if (result == FrameParser::Result::NeedMore) {
			return;
		} else if (result == FrameParser::Result::Error) {
			log("stream " + std::to_string(id) + ": bad frame");
			finish(stream);
			if (stream->gotHello) {
				requestReopen(id, false);
			} else {
				attemptFailed(stream, 0, {}, "bad frame");
			}
			return;
		}
		handle(frame, stream);
	}
}

void Session::downEnded(int id, int status, const std::string &error) {
	const auto i = _streams.find(id);
	if (_closed || i == end(_streams) || i->second->finished) {
		return;
	}
	const auto stream = i->second;
	finish(stream);
	if (stream->gotHello) {
		log("stream " + std::to_string(id) + ": ended ("
			+ (error.empty() ? std::string("no error") : error) + ")");
		requestReopen(id, false);
	} else {
		attemptFailed(stream, status, stream->errorBody, error);
	}
}

void Session::armWatchdog(const std::shared_ptr<Stream> &stream) {
	stream->lastFrame = _scheduler.now();
	if (!stream->watchdog) {
		const auto ping = std::max(_hello ? _hello->ping : kDefaultPing, 1);
		scheduleWatchdog(stream, 3. * ping + 5.);
	}
}

void Session::scheduleWatchdog(
		const std::shared_ptr<Stream> &stream,
		double delay) {
	// Nothing for three PING intervals: the stream is dead even if TCP is
	// not. One timer per stream, moved on by the frames that came.
	const auto weak = std::weak_ptr<Stream>(stream);
	stream->watchdog = _scheduler.schedule(delay, guard([=, this] {
		const auto strong = weak.lock();
		if (!strong || strong->finished) {
			return;
		}
		strong->watchdog = nullptr;
		const auto ping = std::max(_hello ? _hello->ping : kDefaultPing, 1);
		const auto limit = 3. * ping + 5.;
		const auto left = strong->lastFrame + limit - _scheduler.now();
		if (left > 0.) {
			scheduleWatchdog(strong, left);
			return;
		}
		log("stream " + std::to_string(strong->id) + ": silent for "
			+ std::to_string(int(limit)) + " s");
		finish(strong);
		requestReopen(strong->id, false);
	}));
}

void Session::handle(Frame &frame, const std::shared_ptr<Stream> &stream) {
	if (frame.type == Frame::Type::Hello) {
		handleHello(frame.hello, stream);
		return;
	} else if (!stream->gotHello) {
		log("stream " + std::to_string(stream->id)
			+ ": first frame is not HELLO");
		finish(stream);
		attemptFailed(stream, 0, {}, "first frame is not HELLO");
		return;
	}
	armWatchdog(stream);
	switch (frame.type) {
	case Frame::Type::Data: {
		auto skip = std::size_t();
		const auto size = frame.data.size();
		switch (_receiver.accept(frame.value, size, skip)) {
		case Receiver::Outcome::Fresh:
			_counters.bytesDown += std::int64_t(size - skip);
			_counters.overlapBytes += std::int64_t(skip);
			if (onData) {
				onData(frame.data.data() + skip, size - skip);
			}
			if (!_closed && _acks.isDue(ackValue(), window())) {
				sendAck();
			}
			break;
		case Receiver::Outcome::Duplicate:
			_counters.overlapBytes += std::int64_t(size);
			break;
		case Receiver::Outcome::Gap:
			++_counters.gaps;
			log("stream " + std::to_string(stream->id) + ": gap at "
				+ std::to_string(frame.value) + ", have "
				+ std::to_string(_receiver.received()));
			finish(stream);
			requestReopen(stream->id, false);
			break;
		}
	} break;
	case Frame::Type::Rotate:
		requestReopen(stream->id, true);
		break;
	case Frame::Type::Bye:
		++_counters.byes;
		log("stream " + std::to_string(stream->id) + ": BYE "
			+ frame.reason);
		finish(stream);
		requestReopen(stream->id, false);
		break;
	case Frame::Type::End:
		fail({
			.kind = Failure::Kind::End,
			.code = frame.code,
			.text = frame.reason,
		});
		break;
	case Frame::Type::Hello:
	case Frame::Type::Ping:
	case Frame::Type::Pad:
	case Frame::Type::Unknown:
		break;
	}
}

void Session::handleHello(
		const Hello &hello,
		const std::shared_ptr<Stream> &stream) {
	if (stream->gotHello) {
		log("stream " + std::to_string(stream->id) + ": second HELLO");
		finish(stream);
		requestReopen(stream->id, false);
		return;
	}
	const auto valid = stream->resume
		? (hello.sid == _sid && hello.off == stream->off)
		: (hello.off == 0);
	if (!valid || !_down.helloReceived(stream->id)) {
		log("stream " + std::to_string(stream->id)
			+ ": HELLO does not match the request");
		finish(stream);
		attemptFailed(stream, 0, {}, "HELLO does not match the request");
		return;
	}
	stream->gotHello = true;
	Cancel(stream->helloTimer);
	const auto first = _sid.empty();
	_sid = hello.sid;
	_hello = hello;
	++_counters.opens;
	if (!first) {
		if (_reopenIsRotation) {
			++_counters.rotations;
		} else {
			++_counters.resumes;
		}
	}
	_reopenIsRotation = false;
	_resumeDeadline = std::nullopt;
	_resumeDelay = 0.;
	Cancel(_retryTimer);

	const auto rotate = _config.rotateOverride.value_or(
		double(std::max(hello.rotate, kMinRotate)));
	const auto id = stream->id;
	Cancel(_rotateTimer);
	_rotateTimer = _scheduler.schedule(rotate, guard([=, this] {
		requestReopen(id, true);
	}));
	armWatchdog(stream);
	log("stream " + std::to_string(id) + ": HELLO off="
		+ std::to_string(hello.off) + " in "
		+ std::to_string(int((_scheduler.now() - stream->started) * 1000.))
		+ " ms");

	if (first) {
		scheduleAckTimer();
		if (onOpen) {
			onOpen(_scheduler.now() - _openStart);
		}
		if (!_closed) {
			pumpUps();
		}
	}
}

void Session::dropCurrentStream() {
	const auto current = _down.current();
	const auto i = current ? _streams.find(*current) : end(_streams);
	if (i == end(_streams) || i->second->finished) {
		return;
	}
	const auto stream = i->second;
	log("stream " + std::to_string(stream->id) + ": dropped");
	finish(stream);
	requestReopen(stream->id, false);
}

void Session::requestReopen(int id, bool rotation) {
	if (_closed || _sid.empty()) {
		return;
	} else if (!_down.mayReopen(id)) {
		++_counters.ignoredReopens;
		return;
	}
	_reopenIsRotation = rotation;
	Cancel(_rotateTimer);
	startStream(true);
}

void Session::attemptFailed(
		const std::shared_ptr<Stream> &stream,
		int status,
		const std::string &body,
		const std::string &error) {
	_down.attemptFailed(stream->id);
	if (_closed) {
		return;
	}
	const auto now = _scheduler.now();
	if (!stream->resume) {
		// The open request carries the first bytes: it is repeated only
		// when the gateway refused it before making a session.
		if (status == 503
			&& now + kOpenRetryDelay < _openStart + _config.openTimeout) {
			log("open refused with 503, again in 1 s");
			_retryTimer = _scheduler.schedule(kOpenRetryDelay, guard([=, this] {
				_retryTimer = nullptr;
				startStream(false);
			}));
			return;
		} else if (status != 0 && status != 200) {
			fail(RefusedFailure(status, body));
		} else {
			fail(NetworkFailure(error.empty() ? std::string("open failed") : error));
		}
		return;
	} else if (status >= 400 && status < 500) {
		fail(RefusedFailure(status, body));
		return;
	}
	if (!_resumeDeadline) {
		_resumeDeadline = now + _config.resumeWindow;
	}
	if (now >= *_resumeDeadline) {
		fail(NetworkFailure("resume: " + (status
			? ("status " + std::to_string(status))
			: (error.empty() ? std::string("failed") : error))));
		return;
	}
	_reopenIsRotation = false;
	++_counters.downRetries;
	_resumeDelay = NextDelay(_resumeDelay, kResumeDelayCap);
	log("stream " + std::to_string(stream->id) + ": "
		+ (status
			? ("status " + std::to_string(status))
			: (error.empty() ? std::string("failed") : error))
		+ ", again in " + std::to_string(int(_resumeDelay * 1000.)) + " ms");
	_retryTimer = _scheduler.schedule(_resumeDelay, guard([=, this] {
		_retryTimer = nullptr;
		startStream(true);
	}));
}

std::int64_t Session::ackValue() const {
	// While a stream from `off` is opening, acks stay at `off`: the gateway
	// drops acknowledged bytes and ends the session on a stream from below
	// them (409 bad offset), and through the CDN an ack sent after the open
	// request can reach it first.
	auto result = _receiver.received();
	for (const auto &[id, stream] : _streams) {
		if (stream->resume && !stream->gotHello) {
			result = std::min(result, stream->off);
		}
	}
	return result;
}

std::int64_t Session::window() const {
	return _hello ? _hello->window : 0;
}

void Session::scheduleAckTimer() {
	_ackTimer = _scheduler.schedule(_config.ackInterval, guard([=, this] {
		if (_closed) {
			return;
		} else if (_acks.isIdleDue(ackValue())) {
			sendAck();
		}
		scheduleAckTimer();
	}));
}

void Session::sendAck() {
	if (_sid.empty() || _acks.inFlight) {
		return;
	}
	_acks.inFlight = true;
	const auto value = ackValue();
	_http.sendUp(
		request(
			kUpPath,
			{ { "s", _sid } },
			{ { kAckHeader, std::to_string(value) } },
			_config.upTimeout),
		guard([=, this](std::optional<Response> response, std::string) {
			if (_closed) {
				return;
			}
			_acks.inFlight = false;
			if (response && response->status / 100 == 2) {
				_acks.confirmed(value);
				++_counters.acks;
			}
			if (_acks.isDue(ackValue(), window())) {
				sendAck();
			}
		}));
}

void Session::pumpUps() {
	if (_closed || _sid.empty()) {
		return;
	}
	while (auto piece = _up.take()) {
		sendUp(
			piece->seq,
			std::make_shared<const Bytes>(std::move(piece->data)),
			_scheduler.now() + _config.upRetryWindow,
			0.,
			true);
	}
}

void Session::sendUp(
		std::uint64_t seq,
		std::shared_ptr<const Bytes> data,
		double deadline,
		double delay,
		bool first) {
	if (_closed || _sid.empty()) {
		return;
	}
	// After a network error or a 5xx the same `n` with the same bytes goes
	// again: the gateway drops repeats it has already taken.
	const auto ack = ackValue();
	auto extra = std::vector<Field>{
		{ kAckHeader, std::to_string(ack) },
	};
	for (auto &field : DataHeaders(*data)) {
		extra.push_back(std::move(field));
	}
	const auto epoch = _upEpoch;
	++_counters.ups;
	_http.sendUp(
		request(
			kUpPath,
			{ { "s", _sid }, { "n", std::to_string(seq) } },
			std::move(extra),
			_config.upTimeout),
		guard([=, this](std::optional<Response> response, std::string error) {
			if (_closed) {
				return;
			}
			auto problem = error.empty() ? std::string("no answer") : error;
			if (response) {
				if (response->status / 100 == 2) {
					_up.accepted(seq);
					_acks.confirmed(ack);
					if (response->duplicate) {
						++_counters.upDuplicates;
					}
					if (first) {
						_counters.bytesUp += std::int64_t(data->size());
					}
					pumpUps();
					return;
				} else if (response->status < 500) {
					fail(RefusedFailure(response->status, response->body));
					return;
				}
				problem = "status " + std::to_string(response->status);
			} else if (epoch == _upEpoch) {
				// The connection of the ups may be dead: next ones go
				// on a new one.
				++_upEpoch;
				_http.resetUp();
			}
			if (_scheduler.now() >= deadline) {
				fail(NetworkFailure("up " + std::to_string(seq) + ": " + problem));
				return;
			}
			++_counters.upRetries;
			const auto next = NextDelay(delay, kUpDelayCap);
			_scheduler.schedule(next, guard([=, this] {
				sendUp(seq, data, deadline, next, false);
			}));
		}));
}

} // namespace Tgeshka::H2
