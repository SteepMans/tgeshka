/*
This file is part of TGeshka, an unofficial client
based on Telegram Desktop (GPLv3).

Unit test of the HTTP transport through the CDN (tgeshka_h2_wire,
tgeshka_h2_session): frames, assembly by offset, data in headers, the up
queue, and whole sessions against a simulated gateway in virtual time -
rotations with BYE before HELLO (the CDN order), down requests that reach the
gateway after later ups, broken and silent down streams, lost and refused
ups, END, refusals. Plain C++, no Qt, see .github/workflows/h2-transport.yml.
*/
#include "tgeshka/tgeshka_h2_session.h"

#include <algorithm>
#include <cstdio>
#include <functional>
#include <memory>
#include <queue>
#include <set>
#include <utility>

namespace {

using namespace Tgeshka::H2;

constexpr auto kToken = "tc_test_token_0123456789";
constexpr auto kClient = "desktop/0.1.6";

class Checker final {
public:
	void check(bool condition, const std::string &message) {
		if (condition) {
			++passed;
		} else {
			++failed;
			std::printf("FAIL [%s]: %s\n", section.c_str(), message.c_str());
		}
	}

	int passed = 0;
	int failed = 0;
	std::string section;

};

class SplitMix64 final {
public:
	explicit SplitMix64(std::uint64_t seed) : _state(seed) {
	}

	std::uint64_t next() {
		_state += 0x9E3779B97F4A7C15ULL;
		auto z = _state;
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
		return z ^ (z >> 31);
	}

private:
	std::uint64_t _state = 0;

};

[[nodiscard]] Bytes FrameBytes(std::uint8_t type, const Bytes &payload) {
	const auto n = payload.size();
	auto result = Bytes{
		type,
		std::uint8_t((n >> 16) & 0xFF),
		std::uint8_t((n >> 8) & 0xFF),
		std::uint8_t(n & 0xFF),
	};
	result.insert(end(result), begin(payload), end(payload));
	return result;
}

[[nodiscard]] Bytes BigEndian64(std::int64_t value) {
	auto result = Bytes(8);
	for (auto i = 0; i != 8; ++i) {
		result[i] = std::uint8_t((std::uint64_t(value) >> (56 - 8 * i)) & 0xFF);
	}
	return result;
}

[[nodiscard]] Bytes Concat(Bytes a, const Bytes &b) {
	a.insert(end(a), begin(b), end(b));
	return a;
}

[[nodiscard]] Bytes FromText(const std::string &text) {
	return Bytes(begin(text), end(text));
}

[[nodiscard]] Bytes DataFrame(std::int64_t offset, const Bytes &data) {
	return FrameBytes(2, Concat(BigEndian64(offset), data));
}

[[nodiscard]] Bytes HelloFrame(
		const std::string &sid,
		std::int64_t off,
		int window,
		int ping,
		int rotate,
		int maxAge,
		int idle) {
	const auto json = "{\"v\": 1, \"sid\":\"" + sid
		+ "\",\"off\":" + std::to_string(off)
		+ ",\"win\":" + std::to_string(window)
		+ ",\"ping\":" + std::to_string(ping)
		+ ",\"rotate\":" + std::to_string(rotate)
		+ ",\"max\":" + std::to_string(maxAge)
		+ ",\"idle\":" + std::to_string(idle)
		+ ",\"extra\":{\"a\":[1,\"]\"]}}";
	return FrameBytes(1, FromText(json));
}

[[nodiscard]] Bytes EndFrame(int code, const std::string &reason) {
	return FrameBytes(7, Concat(
		Bytes{ std::uint8_t((code >> 8) & 0xFF), std::uint8_t(code & 0xFF) },
		FromText(reason)));
}

[[nodiscard]] std::optional<Bytes> DecodeBase64Url(const std::string &text) {
	auto result = Bytes();
	auto buffer = std::uint32_t();
	auto bits = 0;
	for (const auto c : text) {
		auto value = 0;
		if (c >= 'A' && c <= 'Z') {
			value = c - 'A';
		} else if (c >= 'a' && c <= 'z') {
			value = c - 'a' + 26;
		} else if (c >= '0' && c <= '9') {
			value = c - '0' + 52;
		} else if (c == '-') {
			value = 62;
		} else if (c == '_') {
			value = 63;
		} else {
			return std::nullopt;
		}
		buffer = (buffer << 6) | std::uint32_t(value);
		bits += 6;
		if (bits >= 8) {
			bits -= 8;
			result.push_back(std::uint8_t((buffer >> bits) & 0xFF));
		}
	}
	return result;
}

[[nodiscard]] std::string Lower(std::string text) {
	for (auto &c : text) {
		if (c >= 'A' && c <= 'Z') {
			c = char(c - 'A' + 'a');
		}
	}
	return text;
}

[[nodiscard]] std::optional<std::string> Value(
		const std::vector<Field> &fields,
		const std::string &name) {
	for (const auto &field : fields) {
		if (Lower(field.name) == Lower(name)) {
			return field.value;
		}
	}
	return std::nullopt;
}

[[nodiscard]] std::optional<Bytes> DataFromHeaders(
		const std::vector<Field> &headers) {
	auto joined = std::string();
	auto index = 0;
	while (const auto value = Value(
			headers,
			kDataHeaderPrefix + std::to_string(index))) {
		joined += *value;
		++index;
	}
	if (!index) {
		return Bytes();
	}
	return DecodeBase64Url(joined);
}

class VirtualClock final : public Scheduler {
public:
	[[nodiscard]] double now() override {
		return _now;
	}

	CancellablePtr schedule(
			double delay,
			std::function<void()> callback) override {
		const auto item = std::make_shared<Item>();
		item->time = _now + std::max(0., delay);
		item->order = ++_order;
		item->block = std::move(callback);
		_items.push(item);
		return item;
	}

	void run(double till) {
		while (!_items.empty()) {
			const auto item = _items.top();
			if (!item->block) {
				_items.pop();
				continue;
			} else if (item->time > till) {
				break;
			}
			_items.pop();
			_now = std::max(_now, item->time);
			auto block = std::exchange(item->block, nullptr);
			block();
		}
		_now = std::max(_now, till);
	}

	void advance(double seconds) {
		run(_now + seconds);
	}

private:
	struct Item final : Cancellable {
		void cancel() override {
			block = nullptr;
		}

		double time = 0.;
		std::uint64_t order = 0;
		std::function<void()> block;
	};
	struct Later {
		bool operator()(
				const std::shared_ptr<Item> &a,
				const std::shared_ptr<Item> &b) const {
			return (a->time != b->time)
				? (a->time > b->time)
				: (a->order > b->order);
		}
	};

	double _now = 1000.;
	std::uint64_t _order = 0;
	std::priority_queue<
		std::shared_ptr<Item>,
		std::vector<std::shared_ptr<Item>>,
		Later> _items;

};

class FakeGateway final : public Http {
public:
	struct Options {
		double latency = 0.05;
		// Through the CDN BYE of the replaced stream comes before HELLO.
		bool byeBeforeHello = true;
		double helloDelay = 0.4;
		double upFailRate = 0.;
		double upLostRate = 0.;
		std::vector<int> openRefusals;
		std::optional<int> resumeStatus;
		bool silentOpen = false;
		// A down request reaches the gateway this much later than it was
		// made: ups made after it can come first.
		double downDelay = 0.;
		int rotate = 210;
		int maxAge = 285;
		int ping = 20;
		int window = 1 << 20;
		int idle = 45;
	};

	struct ServerStream {
		int id = 0;
		DownEvents events;
		double started = 0.;
		bool cancelled = false;
		bool serverDone = false;
		bool silent = false;
		bool helloSent = false;
		std::int64_t pos = 0;
		double lastDelivery = 0.;
	};

	FakeGateway(VirtualClock &clock, Options options, std::uint64_t seed)
	: options(std::move(options))
	, _clock(clock)
	, _rng(seed) {
	}

	CancellablePtr openDown(
			const Request &request,
			DownEvents events) override {
		++downRequests;
		checkCommon(request);
		const auto stream = std::make_shared<ServerStream>();
		stream->id = ++_streamIds;
		stream->events = std::move(events);
		stream->started = _clock.now();
		stream->lastDelivery = stream->started;
		if (options.downDelay > 0.) {
			_clock.schedule(options.downDelay, [=, this] {
				serveDown(request, stream);
			});
		} else {
			serveDown(request, stream);
		}
		return std::make_shared<Handle>(stream);
	}

	void sendUp(const Request &request, UpDone done) override {
		++upRequests;
		checkCommon(request);
		++upsInFlight;
		maxUpsInFlight = std::max(maxUpsInFlight, upsInFlight);
		const auto roll = random();
		_clock.schedule(options.latency, [=, this] {
			--upsInFlight;
			if (Value(request.query, "fin") == "1") {
				++fins;
				sessionClosed = true;
				done(Response{ .status = 204 }, {});
				return;
			} else if (roll < options.upFailRate) {
				done(Response{
					.status = 503,
					.body = "{\"error\":\"busy\",\"code\":1013}",
				}, {});
				return;
			} else if (Value(request.query, "s") != sid || sessionClosed) {
				done(Response{
					.status = 410,
					.body = "{\"error\":\"no session\"}",
				}, {});
				return;
			}
			if (const auto ack = Value(request.headers, kAckHeader)) {
				const auto value = std::int64_t(std::stoll(*ack));
				if (value > std::int64_t(sent.size())) {
					problems.push_back("ack beyond sent");
				}
				acked = std::max(acked, value);
			}
			auto duplicate = false;
			if (const auto n = Value(request.query, "n")) {
				const auto seq = std::uint64_t(std::stoull(*n));
				const auto data = DataFromHeaders(request.headers);
				if (!data || data->empty()) {
					problems.push_back("up without data");
					done(Response{ .status = 400 }, {});
					return;
				}
				maxPiece = std::max(maxPiece, data->size());
				if (seq < expected || held.contains(seq)) {
					duplicate = true;
					++duplicates;
				} else if (seq == expected) {
					appendUpstream(*data, false);
					++expected;
					for (auto i = held.find(expected)
						; i != end(held)
						; i = held.find(expected)) {
						appendUpstream(i->second, false);
						held.erase(i);
						++expected;
					}
				} else {
					held[seq] = *data;
				}
			} else {
				++ackOnly;
			}
			if (roll < options.upFailRate + options.upLostRate) {
				// Taken, but the answer is lost: the client sees a timeout.
				_clock.schedule(1., [=] {
					done(std::nullopt, "timed out");
				});
				return;
			}
			done(Response{ .status = 204, .duplicate = duplicate }, {});
		});
	}

	void resetUp() override {
		++resets;
	}

	void invalidate() override {
		invalidated = true;
	}

	// Breaks the current stream in the middle of a frame.
	void breakCurrent() {
		if (const auto stream = current) {
			const auto partial = FrameBytes(3, BigEndian64(1));
			deliver(stream, Bytes(begin(partial), begin(partial) + 5));
			endStream(stream, "connection lost");
		}
	}

	// The current stream stops sending anything but stays open.
	void silenceCurrent() {
		if (current) {
			current->silent = true;
		}
	}

	void endSession(int code, const std::string &reason) {
		if (const auto stream = current) {
			deliver(stream, EndFrame(code, reason));
			endStream(stream, {});
			sessionClosed = true;
		}
	}

	Options options;

	std::string sid;
	bool sessionClosed = false;
	Bytes sent;
	Bytes upstream;
	std::uint64_t expected = 0;
	std::map<std::uint64_t, Bytes> held;
	std::int64_t acked = 0;
	std::shared_ptr<ServerStream> current;

	int downRequests = 0;
	int resumeRequests = 0;
	int upRequests = 0;
	int ackOnly = 0;
	int duplicates = 0;
	int fins = 0;
	int upsInFlight = 0;
	int maxUpsInFlight = 0;
	int resets = 0;
	bool invalidated = false;
	std::size_t maxPiece = 0;
	std::size_t maxHeaderChars = 0;
	int maxDataHeaders = 0;
	std::size_t openDataBytes = 0;
	std::vector<std::string> problems;

private:
	class Handle final : public Cancellable {
	public:
		explicit Handle(std::shared_ptr<ServerStream> stream)
		: _stream(std::move(stream)) {
		}

		void cancel() override {
			_stream->cancelled = true;
		}

	private:
		std::shared_ptr<ServerStream> _stream;

	};

	[[nodiscard]] double random() {
		return double(_rng.next() % 1000000) / 1000000.;
	}

	void checkCommon(const Request &request) {
		const auto r = Value(request.query, "r");
		if (!r) {
			problems.push_back("request without r");
			return;
		} else if (_rSeen.contains(*r)) {
			problems.push_back("r=" + *r + " repeated");
		}
		_rSeen.emplace(*r);
		if (Value(request.headers, "Authorization")
			!= ("Bearer " + std::string(kToken))) {
			problems.push_back("no Authorization");
		}
		if (Value(request.headers, kClientHeader) != kClient) {
			problems.push_back("no X-TGeshka-Client");
		}
		if (Value(request.headers, "Range")) {
			problems.push_back("Range sent");
		}
		auto count = 0;
		for (const auto &header : request.headers) {
			if (header.name.rfind(kDataHeaderPrefix, 0) != 0) {
				continue;
			}
			++count;
			maxHeaderChars = std::max(maxHeaderChars, header.value.size());
			if (header.value.empty()
				|| header.value.find_first_of("=+/") != std::string::npos) {
				problems.push_back("bad data header");
			}
		}
		maxDataHeaders = std::max(maxDataHeaders, count);
	}

	// Delivery to a stream keeps the order of its events.
	void deliver(
			const std::shared_ptr<ServerStream> &stream,
			const Bytes &bytes,
			std::optional<double> delay = std::nullopt) {
		for (auto offset = std::size_t(); offset < bytes.size();) {
			const auto size = std::min(
				bytes.size() - offset,
				std::size_t(1 + _rng.next() % 3000));
			const auto chunk = Bytes(
				begin(bytes) + offset,
				begin(bytes) + offset + size);
			offset += size;
			const auto time = std::max(
				_clock.now() + delay.value_or(options.latency),
				stream->lastDelivery);
			stream->lastDelivery = time;
			_clock.schedule(time - _clock.now(), [=] {
				if (!stream->cancelled) {
					stream->events.data(200, chunk.data(), chunk.size());
				}
			});
		}
	}

	void endStream(
			const std::shared_ptr<ServerStream> &stream,
			const std::string &error,
			std::optional<double> delay = std::nullopt) {
		stream->serverDone = true;
		if (current == stream) {
			current = nullptr;
		}
		const auto time = std::max(
			_clock.now() + delay.value_or(options.latency),
			stream->lastDelivery);
		stream->lastDelivery = time;
		_clock.schedule(time - _clock.now(), [=] {
			if (!stream->cancelled) {
				stream->events.ended(200, error);
			}
		});
	}

	void refuse(
			const std::shared_ptr<ServerStream> &stream,
			int status,
			const std::string &error,
			std::optional<int> code = std::nullopt) {
		stream->serverDone = true;
		const auto body = "{\"error\":\"" + error + "\""
			+ (code ? (",\"code\":" + std::to_string(*code)) : std::string())
			+ "}";
		stream->lastDelivery = _clock.now() + options.latency;
		_clock.schedule(options.latency, [=] {
			if (stream->cancelled) {
				return;
			}
			stream->events.data(
				status,
				reinterpret_cast<const std::uint8_t*>(body.data()),
				body.size());
			if (!stream->cancelled) {
				stream->events.ended(status, {});
			}
		});
	}

	void pump(const std::shared_ptr<ServerStream> &stream) {
		if (!stream
			|| stream != current
			|| !stream->helloSent
			|| stream->serverDone
			|| stream->cancelled
			|| stream->silent) {
			return;
		}
		auto wrote = false;
		while (stream->pos < std::int64_t(sent.size())) {
			const auto from = std::size_t(stream->pos);
			const auto till = std::min(sent.size(), from + 16384);
			deliver(stream, DataFrame(
				stream->pos,
				Bytes(begin(sent) + from, begin(sent) + till)));
			stream->pos = std::int64_t(till);
			wrote = true;
		}
		if (wrote) {
			deliver(stream, FrameBytes(4, Bytes(44)));
		}
	}

	void schedulePing(const std::shared_ptr<ServerStream> &stream) {
		_clock.schedule(options.ping, [=, this] {
			if (stream->cancelled || stream->serverDone) {
				return;
			} else if (!stream->silent) {
				deliver(stream, FrameBytes(3, BigEndian64(
					std::int64_t(_clock.now() * 1000.))));
			}
			schedulePing(stream);
		});
	}

	void startTimers(const std::shared_ptr<ServerStream> &stream) {
		schedulePing(stream);
		_clock.schedule(options.rotate, [=, this] {
			if (!stream->cancelled && !stream->serverDone && !stream->silent) {
				deliver(stream, FrameBytes(5, {}));
			}
		});
		_clock.schedule(options.maxAge, [=, this] {
			if (!stream->cancelled && !stream->serverDone) {
				deliver(stream, FrameBytes(6, FromText("max age")));
				endStream(stream, {});
			}
		});
	}

	void appendUpstream(const Bytes &bytes, bool skippingInit) {
		upstream.insert(end(upstream), begin(bytes), end(bytes));
		const auto skip = skippingInit
			? std::min(bytes.size(), std::size_t(64))
			: std::size_t(0);
		if (bytes.size() > skip) {
			sent.insert(end(sent), begin(bytes) + skip, end(bytes));
			pump(current);
		}
	}

	[[nodiscard]] Bytes hello(std::int64_t off) const {
		return HelloFrame(
			sid,
			off,
			options.window,
			options.ping,
			options.rotate,
			options.maxAge,
			options.idle);
	}

	void serveDown(
			const Request &request,
			const std::shared_ptr<ServerStream> &stream) {
		if (const auto s = Value(request.query, "s")) {
			++resumeRequests;
			if (options.resumeStatus) {
				refuse(stream, *options.resumeStatus, "no session");
				return;
			}
			const auto offText = Value(request.query, "off");
			if (*s != sid || sessionClosed || !offText) {
				refuse(stream, 410, "no session");
				return;
			}
			const auto off = std::int64_t(std::stoll(*offText));
			if (off > std::int64_t(sent.size()) || off < acked) {
				problems.push_back("bad offset " + std::to_string(off)
					+ " (sent " + std::to_string(sent.size())
					+ ", acked " + std::to_string(acked) + ")");
				refuse(stream, 409, "bad offset");
				return;
			}
			acked = std::max(acked, off);
			const auto old = std::exchange(current, stream);
			stream->pos = off;
			if (old && !old->serverDone) {
				if (options.byeBeforeHello) {
					deliver(old, FrameBytes(6, FromText("replaced")));
					endStream(old, {});
					deliver(stream, hello(off), options.helloDelay);
				} else {
					deliver(stream, hello(off));
					deliver(
						old,
						FrameBytes(6, FromText("replaced")),
						options.helloDelay);
					endStream(old, {}, options.helloDelay);
				}
			} else {
				deliver(stream, hello(off));
			}
			stream->helloSent = true;
			pump(stream);
			startTimers(stream);
			return;
		}
		if (!options.openRefusals.empty()) {
			const auto status = options.openRefusals.front();
			options.openRefusals.erase(begin(options.openRefusals));
			if (status == 503) {
				refuse(stream, status, "busy", 1013);
			} else {
				refuse(stream, status, "not found");
			}
			return;
		} else if (options.silentOpen) {
			return;
		}
		const auto data = DataFromHeaders(request.headers);
		if (!data || data->size() < 64) {
			problems.push_back("open without 64 bytes");
			refuse(stream, 400, "bad request");
			return;
		} else if (!sid.empty()) {
			problems.push_back("second session opened");
		}
		openDataBytes = data->size();
		sid = "sid" + std::to_string(_rng.next() % 1000000);
		current = stream;
		deliver(stream, hello(0));
		stream->helloSent = true;
		appendUpstream(*data, true);
		startTimers(stream);
	}

	VirtualClock &_clock;
	SplitMix64 _rng;
	std::set<std::string> _rSeen;
	int _streamIds = 0;

};

class Harness final {
public:
	explicit Harness(
		FakeGateway::Options options = {},
		std::uint64_t seed = 1,
		std::function<void(Session::Config&)> configure = nullptr)
	: server(clock, std::move(options), seed)
	, _rng(seed + 77) {
		auto config = Session::Config{
			.token = kToken,
			.client = kClient,
			.hint = "149.154.167.51:443",
		};
		if (configure) {
			configure(config);
		}
		session = std::make_unique<Session>(config, server, clock);
		session->onData = [=, this](const std::uint8_t *data, std::size_t size) {
			received.insert(end(received), data, data + size);
		};
		session->onFailure = [=, this](const Session::Failure &value) {
			failure = value;
		};
		session->onOpen = [=, this](double seconds) {
			openSeconds = seconds;
		};
	}

	[[nodiscard]] Bytes randomBytes(std::size_t count) {
		auto result = Bytes(count);
		for (auto &byte : result) {
			byte = std::uint8_t(_rng.next());
		}
		return result;
	}

	// The 64-byte init and a first packet, written together.
	void start(std::size_t firstPacket = 40) {
		const auto packet = randomBytes(firstPacket);
		const auto bytes = Concat(randomBytes(64), packet);
		written.insert(end(written), begin(packet), end(packet));
		session->write(bytes.data(), bytes.size());
	}

	void write(std::size_t count) {
		const auto bytes = randomBytes(count);
		written.insert(end(written), begin(bytes), end(bytes));
		session->write(bytes.data(), bytes.size());
	}

	// Writes a random piece every `every` seconds for `duration` seconds.
	void traffic(double duration, double every, std::size_t maxSize) {
		const auto till = clock.now() + duration;
		while (clock.now() < till && !failure) {
			write(1 + std::size_t(_rng.next() % maxSize));
			clock.advance(every);
		}
	}

	[[nodiscard]] bool echoMatches() const {
		return received == written;
	}

	[[nodiscard]] std::string failureText() const {
		return failure ? failure->describe() : std::string("none");
	}

	VirtualClock clock;
	FakeGateway server;
	std::unique_ptr<Session> session;
	Bytes written;
	Bytes received;
	std::optional<Session::Failure> failure;
	std::optional<double> openSeconds;

private:
	SplitMix64 _rng;

};

[[nodiscard]] std::string Problems(const FakeGateway &server) {
	auto result = std::string();
	for (auto i = std::size_t(); i != std::min(server.problems.size(), std::size_t(3)); ++i) {
		result += server.problems[i] + "; ";
	}
	return result;
}

void TestParser(Checker &c) {
	c.section = "parser";
	auto stream = Bytes();
	const auto add = [&](const Bytes &bytes) {
		stream.insert(end(stream), begin(bytes), end(bytes));
	};
	add(HelloFrame("abc", 5, 1024, 20, 210, 285, 45));
	add(DataFrame(5, { 1, 2, 3 }));
	add(FrameBytes(3, BigEndian64(123456)));
	add(FrameBytes(4, Bytes(44)));
	add(FrameBytes(9, { 7, 7 }));
	add(FrameBytes(5, {}));
	add(FrameBytes(6, FromText("replaced")));
	add(EndFrame(4401, "revoked"));
	using Type = Frame::Type;
	const auto expected = std::vector<Frame>{
		{
			.type = Type::Hello,
			.hello = {
				.version = 1,
				.sid = "abc",
				.off = 5,
				.window = 1024,
				.ping = 20,
				.rotate = 210,
				.maxAge = 285,
				.idle = 45,
			},
		},
		{ .type = Type::Data, .value = 5, .data = { 1, 2, 3 } },
		{ .type = Type::Ping, .value = 123456 },
		{ .type = Type::Pad },
		{ .type = Type::Unknown, .code = 9 },
		{ .type = Type::Rotate },
		{ .type = Type::Bye, .reason = "replaced" },
		{ .type = Type::End, .code = 4401, .reason = "revoked" },
	};
	for (const auto split : { 1, 2, 3, 7, 1000 }) {
		auto parser = FrameParser();
		auto frames = std::vector<Frame>();
		auto error = false;
		for (auto offset = std::size_t(); offset < stream.size();) {
			const auto till = std::min(stream.size(), offset + split);
			parser.append(stream.data() + offset, till - offset);
			offset = till;
			auto frame = Frame();
			while (true) {
				const auto result = parser.next(frame);
				if (result == FrameParser::Result::Frame) {
					frames.push_back(frame);
					continue;
				} else if (result == FrameParser::Result::Error) {
					error = true;
				}
				break;
			}
		}
		c.check(!error && frames == expected, "split " + std::to_string(split));
		c.check(!parser.buffered(), "split " + std::to_string(split) + ": bytes left");
	}
	const auto parseOne = [](const Bytes &bytes) {
		auto parser = FrameParser();
		parser.append(bytes.data(), bytes.size());
		auto frame = Frame();
		return parser.next(frame);
	};
	c.check(parseOne(FrameBytes(2, { 0, 0, 0 })) == FrameParser::Result::Error, "short DATA is an error");
	c.check(parseOne(FrameBytes(1, FromText("{\"v\":1}"))) == FrameParser::Result::Error, "HELLO without sid is an error");
	const auto partial = DataFrame(0, { 1, 2, 3, 4 });
	c.check(parseOne(Bytes(begin(partial), begin(partial) + 10)) == FrameParser::Result::NeedMore, "a partial frame waits for more bytes");
}

void TestJson(Checker &c) {
	c.section = "json";
	const auto fields = ParseJsonObject(" {\"error\" : \"busy\\\"x\", \"code\":1013, \"x\":[{\"y\":\"}\"}], \"f\":1.5e3, \"t\":true} ");
	c.check(fields.has_value(), "parsed");
	if (fields) {
		c.check(fields->strings.at("error") == "busy\"x", "string with escape");
		c.check(fields->numbers.at("code") == 1013, "number");
		c.check(fields->numbers.at("f") == 1, "float as its integer part");
	}
	c.check(!ParseJsonObject("{\"a\":").has_value(), "broken object");
	c.check(!ParseJsonObject("not json").has_value(), "not an object");
	c.check(ParseJsonObject("{}").has_value(), "empty object");
}

void TestReceiver(Checker &c) {
	c.section = "receiver";
	auto receiver = Receiver();
	auto skip = std::size_t();
	c.check(receiver.accept(0, 4, skip) == Receiver::Outcome::Fresh && skip == 0, "first bytes");
	c.check(receiver.accept(2, 4, skip) == Receiver::Outcome::Fresh && skip == 2, "overlap gives the new tail");
	c.check(receiver.accept(0, 3, skip) == Receiver::Outcome::Duplicate, "repeat is dropped");
	c.check(receiver.accept(6, 0, skip) == Receiver::Outcome::Duplicate, "empty DATA at the end");
	c.check(receiver.accept(9, 1, skip) == Receiver::Outcome::Gap, "gap");
	c.check(receiver.received() == 6, "received " + std::to_string(receiver.received()));
}

void TestDataHeaders(Checker &c) {
	c.section = "data headers";
	auto small = Bytes(70);
	for (auto i = 0; i != 70; ++i) {
		small[i] = std::uint8_t(i);
	}
	const auto headers = DataHeaders(small);
	c.check(headers.size() == 1 && headers[0].name == "X-T-D0" && headers[0].value.size() == 94, "70 bytes -> one header of 94 characters");
	auto rng = SplitMix64(5);
	auto big = Bytes(32768);
	for (auto &byte : big) {
		byte = std::uint8_t(rng.next());
	}
	const auto pieces = DataHeaders(big);
	c.check(pieces.size() == 3
		&& pieces[0].value.size() == 16384
		&& pieces[1].value.size() == 16384
		&& pieces[2].value.size() == 10923, "32 KiB -> 16384 + 16384 + 10923");
	c.check(pieces.size() == 3 && pieces[2].name == "X-T-D2", "names");
	c.check(std::all_of(begin(pieces), end(pieces), [](const Field &field) {
		return field.value.find_first_of("=+/") == std::string::npos;
	}), "base64url alphabet without padding");
	c.check(DataFromHeaders(pieces) == big, "round trip");
	for (const auto n : { 1, 2, 3, 64, 65, 100 }) {
		auto data = Bytes(n);
		for (auto i = 0; i != n; ++i) {
			data[i] = std::uint8_t(i * 37);
		}
		c.check(DataFromHeaders(DataHeaders(data)) == data, "round trip " + std::to_string(n));
	}
	c.check(DataHeaders({}).empty(), "no data, no headers");
	c.check(NextDelay(0., 5.) == 0.2 && NextDelay(3.2, 5.) == 5., "backoff");
}

void TestUpQueue(Checker &c) {
	c.section = "up queue";
	auto queue = UpQueue(4);
	const auto big = Bytes(100000);
	queue.enqueue(big.data(), big.size());
	auto sizes = std::vector<std::size_t>();
	while (const auto piece = queue.take()) {
		c.check(piece->seq == sizes.size(), "seq " + std::to_string(piece->seq));
		sizes.push_back(piece->data.size());
	}
	c.check(sizes == std::vector<std::size_t>{ 32768, 32768, 32768, 1696 }, "pieces");
	c.check(!queue.take(), "nothing more");
	const auto small = Bytes(10);
	for (auto i = 0; i != 10; ++i) {
		queue.enqueue(small.data(), small.size());
	}
	c.check(!queue.take(), "window of 4 is full");
	queue.accepted(1);
	const auto joined = queue.take();
	c.check(joined && joined->data.size() == 100 && joined->seq == 4, "small writes join into one piece");
	c.check(queue.inFlight() == 4, "in flight " + std::to_string(queue.inFlight()));
	for (const auto seq : { 0, 2, 3, 4 }) {
		queue.accepted(seq);
	}
	c.check(queue.empty(), "empty after all accepted");
}

void TestDownState(Checker &c) {
	c.section = "down state";
	auto state = DownState();
	const auto first = state.beginAttempt();
	c.check(first.has_value(), "first attempt");
	c.check(!state.beginAttempt(), "one attempt at a time");
	c.check(state.helloReceived(*first), "first HELLO");
	c.check(state.mayReopen(*first), "current may reopen");
	// Rotation: the new stream opens, BYE "replaced" of the old one first.
	const auto second = state.beginAttempt();
	c.check(second.has_value(), "second attempt");
	c.check(!state.mayReopen(*first), "BYE of the old stream while the new one opens is ignored");
	c.check(state.helloReceived(*second), "HELLO of the new stream");
	c.check(!state.mayReopen(*first), "the old stream may not reopen after HELLO of the new one");
	c.check(state.mayReopen(*second), "the new stream is current");
	const auto third = state.beginAttempt();
	c.check(third.has_value(), "third attempt");
	state.attemptFailed(*third);
	c.check(!state.mayReopen(*second), "retry pending: no reopen from the old stream");
	c.check(state.beginAttempt().has_value(), "retry may start");
}

void TestRotationsThroughCdn(Checker &c) {
	c.section = "rotations, BYE before HELLO";
	auto h = Harness({}, 11);
	h.start();
	h.clock.advance(1.);
	c.check(h.openSeconds.has_value(), "opened");
	h.traffic(30. * 60., 0.7, 3000);
	h.clock.advance(5.);
	const auto &counters = h.session->counters();
	c.check(!h.failure, "failure " + h.failureText());
	c.check(h.echoMatches(), "echo: wrote " + std::to_string(h.written.size()) + ", got " + std::to_string(h.received.size()));
	c.check(counters.rotations >= 8 && counters.rotations <= 9, "rotations " + std::to_string(counters.rotations));
	c.check(counters.resumes == 0, "resumes " + std::to_string(counters.resumes));
	c.check(h.server.downRequests == counters.opens, "down requests " + std::to_string(h.server.downRequests) + ", opens " + std::to_string(counters.opens));
	c.check(counters.ignoredReopens >= counters.rotations, "ignored BYE/ROTATE " + std::to_string(counters.ignoredReopens));
	c.check(counters.gaps == 0, "gaps " + std::to_string(counters.gaps));
	c.check(h.server.problems.empty(), "server: " + Problems(h.server));
	c.check(h.server.openDataBytes == 104, "open carried init and first packet: " + std::to_string(h.server.openDataBytes));
	std::printf("  rotations %d, opens %d, ups %d, acks %d, ignored reopens %d\n", counters.rotations, counters.opens, counters.ups, counters.acks, counters.ignoredReopens);
}

void TestAckOvertakesReopen(Checker &c) {
	c.section = "ack overtakes the reopen";
	// Through the CDN a down request can reach the gateway after ups made
	// later. Their X-T-Ack must not pass the `off` of that request.
	auto options = FakeGateway::Options();
	options.downDelay = 0.6;
	auto h = Harness(options, 17);
	h.start();
	h.clock.advance(1.);
	h.traffic(12. * 60., 0.2, 800);
	h.clock.advance(5.);
	const auto &counters = h.session->counters();
	c.check(!h.failure, "failure " + h.failureText());
	c.check(h.echoMatches(), "echo: wrote " + std::to_string(h.written.size()) + ", got " + std::to_string(h.received.size()));
	c.check(counters.rotations >= 3 && counters.resumes == 0, "rotations " + std::to_string(counters.rotations) + ", resumes " + std::to_string(counters.resumes));
	c.check(h.server.problems.empty(), "server: " + Problems(h.server));
	c.check(h.server.acked == std::int64_t(h.received.size()), "everything acknowledged in the end: " + std::to_string(h.server.acked));
	std::printf("  rotations %d, ups %d, acks %d\n", counters.rotations, counters.ups, counters.acks);
}

void TestRotationsDirectOrder(Checker &c) {
	c.section = "rotations, HELLO before BYE";
	auto options = FakeGateway::Options();
	options.byeBeforeHello = false;
	auto h = Harness(options, 12);
	h.start();
	h.traffic(15. * 60., 1., 500);
	h.clock.advance(5.);
	const auto &counters = h.session->counters();
	c.check(!h.failure && h.echoMatches(), "echo intact, failure " + h.failureText());
	c.check(counters.rotations >= 4 && counters.resumes == 0, "rotations " + std::to_string(counters.rotations) + ", resumes " + std::to_string(counters.resumes));
	c.check(h.server.downRequests == counters.opens, "no extra reopens");
}

void TestServerRotateFrameOnly(Checker &c) {
	c.section = "ROTATE frame before the timer";
	auto options = FakeGateway::Options();
	options.rotate = 60;
	auto h = Harness(options, 13, [](Session::Config &config) {
		config.rotateOverride = 1000.;
	});
	h.start();
	h.traffic(5. * 60., 1., 500);
	h.clock.advance(2.);
	c.check(!h.failure && h.echoMatches(), "echo intact, failure " + h.failureText());
	c.check(h.session->counters().rotations >= 4, "rotations by ROTATE " + std::to_string(h.session->counters().rotations));
}

void TestBrokenStreams(Checker &c) {
	c.section = "broken down streams";
	auto h = Harness({}, 21);
	h.start();
	h.clock.advance(1.);
	for (auto round = 0; round != 12; ++round) {
		h.traffic(40., 0.5, 4000);
		if (round % 2 == 0) {
			h.server.breakCurrent();
		} else {
			// Break while data is in flight.
			h.write(20000);
			h.clock.advance(0.01);
			h.server.breakCurrent();
		}
	}
	h.traffic(10., 0.5, 100);
	h.clock.advance(5.);
	const auto &counters = h.session->counters();
	c.check(!h.failure, "failure " + h.failureText());
	c.check(h.echoMatches(), "echo: wrote " + std::to_string(h.written.size()) + ", got " + std::to_string(h.received.size()));
	c.check(counters.resumes >= 10, "resumes " + std::to_string(counters.resumes));
	c.check(counters.gaps == 0, "gaps " + std::to_string(counters.gaps));
	c.check(h.server.problems.empty(), "server: " + Problems(h.server));
	std::printf("  resumes %d, rotations %d, overlap %lld bytes\n", counters.resumes, counters.rotations, (long long)counters.overlapBytes);
}

void TestSilentStream(Checker &c) {
	c.section = "silent down stream";
	auto h = Harness({}, 31);
	h.start();
	h.clock.advance(1.);
	h.server.silenceCurrent();
	h.write(100);
	h.clock.advance(60.);
	c.check(h.session->counters().resumes == 0, "no reopen before 3 x ping + 5 s");
	h.clock.advance(10.);
	c.check(h.session->counters().resumes == 1, "reopened after the watchdog: " + std::to_string(h.session->counters().resumes));
	h.traffic(20., 1., 100);
	h.clock.advance(2.);
	c.check(!h.failure && h.echoMatches(), "echo intact after the silent stream");
}

void TestLostUps(Checker &c) {
	c.section = "refused and lost ups";
	auto options = FakeGateway::Options();
	options.upFailRate = 0.2;
	options.upLostRate = 0.1;
	auto h = Harness(options, 41);
	h.start();
	h.clock.advance(1.);
	h.traffic(10. * 60., 0.3, 6000);
	for (auto i = 0; i != 5; ++i) {
		h.write(150000);
		h.clock.advance(0.5);
	}
	h.clock.advance(60.);
	const auto &counters = h.session->counters();
	c.check(!h.failure, "failure " + h.failureText());
	c.check(h.echoMatches(), "echo: wrote " + std::to_string(h.written.size()) + ", got " + std::to_string(h.received.size()));
	c.check(counters.upRetries > 100, "retries " + std::to_string(counters.upRetries));
	c.check(counters.upDuplicates > 0 && counters.upDuplicates <= h.server.duplicates, "duplicates " + std::to_string(h.server.duplicates) + "/" + std::to_string(counters.upDuplicates));
	c.check(h.server.maxUpsInFlight <= 4 + 1, "ups in flight " + std::to_string(h.server.maxUpsInFlight));
	c.check(h.server.maxPiece == 32768, "largest piece " + std::to_string(h.server.maxPiece));
	c.check(h.server.maxDataHeaders <= 3 && h.server.maxHeaderChars <= 16384, "headers " + std::to_string(h.server.maxDataHeaders));
	c.check(h.server.resets > 0, "up connection reset after network errors");
	c.check(h.server.problems.empty(), "server: " + Problems(h.server));
	std::printf("  ups %d, retries %d, duplicates %d, resets %d\n", counters.ups, counters.upRetries, counters.upDuplicates, h.server.resets);
}

void TestAcks(Checker &c) {
	c.section = "acknowledgements";
	auto options = FakeGateway::Options();
	options.window = 64 * 1024;
	auto h = Harness(options, 51);
	h.start();
	h.clock.advance(1.);
	h.write(1000);
	h.clock.advance(6.);
	c.check(h.server.acked == std::int64_t(h.received.size()), "idle ack within 5 s: acked " + std::to_string(h.server.acked));
	const auto before = h.server.ackOnly;
	// The server answers big ups with big downs: acks go by win/4.
	for (auto i = 0; i != 8; ++i) {
		h.write(20000);
		h.clock.advance(0.2);
	}
	h.clock.advance(1.);
	c.check(h.server.ackOnly > before, "acks without data");
	c.check(std::int64_t(h.received.size()) - h.server.acked < options.window, "unacknowledged stays under the window");
	h.clock.advance(6.);
	c.check(h.server.acked == std::int64_t(h.received.size()), "everything acknowledged");
}

void TestEnd(Checker &c) {
	c.section = "END";
	auto h = Harness({}, 61);
	h.start();
	h.clock.advance(1.);
	h.server.endSession(4401, "revoked");
	h.clock.advance(1.);
	const auto expected = Session::Failure{
		.kind = Session::Failure::Kind::End,
		.code = 4401,
		.text = "revoked",
	};
	c.check(h.failure == expected, "failure " + h.failureText());
	c.check(h.server.invalidated, "HTTP layer dropped");
	const auto requests = h.server.downRequests;
	h.clock.advance(120.);
	c.check(h.server.downRequests == requests, "no reopen after END");
}

void TestOpenRefusals(Checker &c) {
	c.section = "open refusals";
	auto options = FakeGateway::Options();
	options.openRefusals = { 404 };
	auto refused = Harness(options, 71);
	refused.start();
	refused.clock.advance(2.);
	const auto notFound = Session::Failure{
		.kind = Session::Failure::Kind::Refused,
		.status = 404,
		.text = "not found",
	};
	c.check(refused.failure == notFound, "404: " + refused.failureText());

	options.openRefusals = { 503, 503 };
	auto busy = Harness(options, 72);
	busy.start();
	busy.clock.advance(5.);
	c.check(!busy.failure && busy.openSeconds, "503 twice, then open: " + busy.failureText());
	busy.traffic(10., 1., 100);
	busy.clock.advance(1.);
	c.check(busy.echoMatches(), "echo after 503");

	options.openRefusals = {};
	options.silentOpen = true;
	auto silent = Harness(options, 73);
	silent.start();
	silent.clock.advance(14.);
	c.check(!silent.failure, "still waiting for HELLO");
	silent.clock.advance(2.);
	const auto noHello = Session::Failure{
		.kind = Session::Failure::Kind::Network,
		.text = "no HELLO",
	};
	c.check(silent.failure == noHello, "no HELLO in 15 s: " + silent.failureText());
}

void TestResumeGone(Checker &c) {
	c.section = "resume refused";
	auto h = Harness({}, 81);
	h.start();
	h.clock.advance(1.);
	h.server.options.resumeStatus = 410;
	h.server.breakCurrent();
	h.clock.advance(2.);
	const auto expected = Session::Failure{
		.kind = Session::Failure::Kind::Refused,
		.status = 410,
		.text = "no session",
	};
	c.check(h.failure == expected, "410: " + h.failureText());
}

void TestResumeRetries(Checker &c) {
	c.section = "resume retries";
	auto h = Harness({}, 82);
	h.start();
	h.clock.advance(1.);
	h.server.options.resumeStatus = 503;
	h.server.breakCurrent();
	h.clock.advance(10.);
	c.check(!h.failure && h.session->counters().downRetries >= 3, "retrying: " + std::to_string(h.session->counters().downRetries));
	h.server.options.resumeStatus = std::nullopt;
	h.clock.advance(6.);
	c.check(!h.failure && h.session->counters().resumes == 1, "resumed after 503s");
	h.server.options.resumeStatus = 503;
	h.server.breakCurrent();
	h.clock.advance(70.);
	const auto expected = Session::Failure{
		.kind = Session::Failure::Kind::Network,
		.text = "resume: status 503",
	};
	c.check(h.failure == expected, "gives up after a minute: " + h.failureText());
}

void TestClose(Checker &c) {
	c.section = "close";
	auto h = Harness({}, 91);
	h.start();
	h.clock.advance(1.);
	h.session->close();
	h.clock.advance(1.);
	c.check(h.server.fins == 1, "fin=1 sent");
	c.check(!h.failure, "close is not a failure");
	const auto requests = h.server.downRequests + h.server.upRequests;
	const auto bytes = Bytes{ 1, 2, 3 };
	h.session->write(bytes.data(), bytes.size());
	h.clock.advance(30.);
	c.check(h.server.downRequests + h.server.upRequests == requests, "nothing after close");
}

void TestWritesBeforeHello(Checker &c) {
	c.section = "writes before HELLO";
	auto options = FakeGateway::Options();
	options.latency = 0.5;
	auto h = Harness(options, 101);
	h.start(40000);
	h.write(500);
	h.write(70000);
	h.clock.advance(0.1);
	c.check(h.server.upRequests == 0, "ups wait for the session id");
	h.clock.advance(10.);
	c.check(!h.failure && h.echoMatches(), "echo: wrote " + std::to_string(h.written.size()) + ", got " + std::to_string(h.received.size()));
	c.check(h.server.openDataBytes == 32768, "open carried 32 KiB: " + std::to_string(h.server.openDataBytes));
}

void TestDestroyedWithWorkPending(Checker &c) {
	c.section = "destroyed with work pending";
	// The owner may drop a session any time between callbacks: timers and
	// answers that come later must not reach it.
	auto options = FakeGateway::Options();
	options.upLostRate = 0.5;
	auto h = Harness(options, 111);
	h.start();
	h.clock.advance(1.);
	h.write(100000);
	h.clock.advance(0.06);
	h.server.breakCurrent();
	h.session = nullptr;
	h.clock.advance(300.);
	c.check(h.server.invalidated, "HTTP layer dropped");
	c.check(!h.failure, "no callbacks after destruction");
}

} // namespace

int main() {
	auto checker = Checker();
	TestParser(checker);
	TestJson(checker);
	TestReceiver(checker);
	TestDataHeaders(checker);
	TestUpQueue(checker);
	TestDownState(checker);
	TestRotationsThroughCdn(checker);
	TestAckOvertakesReopen(checker);
	TestRotationsDirectOrder(checker);
	TestServerRotateFrameOnly(checker);
	TestBrokenStreams(checker);
	TestSilentStream(checker);
	TestLostUps(checker);
	TestAcks(checker);
	TestEnd(checker);
	TestOpenRefusals(checker);
	TestResumeGone(checker);
	TestResumeRetries(checker);
	TestClose(checker);
	TestWritesBeforeHello(checker);
	TestDestroyedWithWorkPending(checker);
	std::printf(
		"%d of %d checks passed\n",
		checker.passed,
		checker.passed + checker.failed);
	return checker.failed ? 1 : 0;
}
