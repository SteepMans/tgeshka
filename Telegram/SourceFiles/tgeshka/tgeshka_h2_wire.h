/*
This file is part of TGeshka, an unofficial client
based on Telegram Desktop (GPLv3).

Wire format of the gateway's HTTP transport (docs/tg-protocol-h2.md in
SteepMans/api-gateway, docs/gateway.md here) and the parts of the client
state that need no network: frames of the down stream, assembly of the down
stream by offset, data in request headers, the queue of up pieces and the
rule which down stream may ask for a reopen. No Qt here, so the unit test
builds with a plain compiler (tests/tgeshka_h2_tests.cpp).
*/
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace Tgeshka::H2 {

using Bytes = std::vector<std::uint8_t>;

inline constexpr auto kDownPath = "/v2/h/down";
inline constexpr auto kUpPath = "/v2/h/up";
inline constexpr auto kDataHeaderPrefix = "X-T-D";
inline constexpr auto kAckHeader = "X-T-Ack";
inline constexpr auto kDupHeader = "X-T-Dup";
inline constexpr auto kClientHeader = "X-TGeshka-Client";

// Data bytes in one request and characters in one data header, as the
// reference client sends them: 32 KiB in headers of 16384 characters stay
// well under the 64 KB request header limit of the CDN.
inline constexpr auto kClientData = std::size_t(32 * 1024);
inline constexpr auto kHeaderChars = std::size_t(16384);

// The obfuscated2 init that must start the up stream.
inline constexpr auto kInitSize = std::size_t(64);

inline constexpr auto kFrameHeaderSize = std::size_t(4);

struct Field {
	std::string name;
	std::string value;
};

// base64url without padding (RFC 4648 section 5).
[[nodiscard]] std::string Base64Url(
	const std::uint8_t *data,
	std::size_t size);

// X-T-D0, X-T-D1, ...: one base64url string cut into pieces.
[[nodiscard]] std::vector<Field> DataHeaders(
	const Bytes &data,
	std::size_t chunk = kHeaderChars);

// Next pause of a retry loop: 0.2 s, then doubled up to `cap`.
[[nodiscard]] double NextDelay(double previous, double cap);

// A flat JSON object: string and integer fields, anything else skipped.
struct JsonFields {
	std::map<std::string, std::string> strings;
	std::map<std::string, std::int64_t> numbers;
};
[[nodiscard]] std::optional<JsonFields> ParseJsonObject(
	std::string_view json);

struct Hello {
	int version = 0;
	std::string sid;
	std::int64_t off = 0;
	std::int64_t window = 0;
	int ping = 0;
	int rotate = 0;
	int maxAge = 0;
	int idle = 0;

	friend inline bool operator==(const Hello &, const Hello &) = default;
};
[[nodiscard]] std::optional<Hello> ParseHello(std::string_view json);

struct Frame {
	enum class Type {
		Hello,
		Data,
		Ping,
		Pad,
		Rotate,
		Bye,
		End,
		Unknown,
	};
	Type type = Type::Unknown;
	Hello hello;
	std::int64_t value = 0; // DATA offset, PING server time in ms.
	Bytes data;
	int code = 0; // END code, the type byte of an unknown frame.
	std::string reason; // BYE and END.

	friend inline bool operator==(const Frame &, const Frame &) = default;
};

// Cuts the body of a down stream into frames: type (1 byte), payload length
// (3 bytes, big endian), payload. A frame that is not complete stays here.
class FrameParser final {
public:
	enum class Result {
		Frame,
		NeedMore,
		Error,
	};

	void append(const std::uint8_t *data, std::size_t size);
	[[nodiscard]] Result next(Frame &frame);
	[[nodiscard]] std::size_t buffered() const;

private:
	void compact();

	Bytes _buffer;
	std::size_t _start = 0;

};

// The down stream as MTProto sees it: bytes in order from offset 0. Two
// streams of a session may overlap during a rotation, so repeated bytes are
// dropped by offset.
class Receiver final {
public:
	enum class Outcome {
		Fresh,
		Duplicate,
		Gap,
	};

	// For Fresh the first `skip` bytes of the piece were received before.
	[[nodiscard]] Outcome accept(
		std::int64_t offset,
		std::size_t size,
		std::size_t &skip);

	// Down bytes handed to MTProto: `off` of a resume, the value of X-T-Ack.
	[[nodiscard]] std::int64_t received() const {
		return _received;
	}

private:
	std::int64_t _received = 0;

};

// X-T-Ack goes in every up; an ack without data when win/4 bytes are not
// acknowledged, or every 5 seconds while something is.
struct Acks {
	std::int64_t acked = 0;
	bool inFlight = false;

	void confirmed(std::int64_t value);
	[[nodiscard]] bool isDue(std::int64_t received, std::int64_t window) const;
	[[nodiscard]] bool isIdleDue(std::int64_t received) const;
};

// Bytes waiting to go up and the numbers of the pieces in flight. A piece
// gets the next number `n` when it is taken and keeps it (and its bytes)
// for every repeat; writes made while the window is full join into one piece.
class UpQueue final {
public:
	struct Piece {
		std::uint64_t seq = 0;
		Bytes data;
	};

	explicit UpQueue(int maxInFlight, std::size_t pieceSize = kClientData);

	void enqueue(const std::uint8_t *data, std::size_t size);
	[[nodiscard]] std::optional<Piece> take();
	void accepted(std::uint64_t seq);

	[[nodiscard]] std::size_t pendingBytes() const;
	[[nodiscard]] std::size_t inFlight() const;
	[[nodiscard]] bool empty() const;

private:
	int _maxInFlight = 1;
	std::size_t _pieceSize = kClientData;
	Bytes _pending;
	std::size_t _pendingStart = 0;
	std::uint64_t _nextSeq = 0;
	std::set<std::uint64_t> _inFlight;

};

// Which down stream is current and whether a new one is being opened. While
// a new stream is being opened (the request is in flight or waits for
// a retry), BYE, a break and ROTATE of the old stream start nothing: through
// the CDN `BYE replaced` of the old stream comes before HELLO of the new one,
// and a reopen on it would replace the stream just opened, and so on in
// a circle. After HELLO the new stream is current and requests of older
// streams are ignored.
class DownState final {
public:
	// Starts an open request, nullopt when one is already in flight.
	[[nodiscard]] std::optional<int> beginAttempt();
	// HELLO of a stream: true if it is the one being opened.
	[[nodiscard]] bool helloReceived(int id);
	// The request failed: the reopen goes on with a retry.
	void attemptFailed(int id);
	// Whether a stream may ask for a new one (ROTATE, BYE, a break, timer).
	[[nodiscard]] bool mayReopen(int id) const;

	[[nodiscard]] std::optional<int> current() const {
		return _current;
	}

private:
	std::optional<int> _current;
	std::optional<int> _attempt;
	bool _reopening = false;
	int _lastId = 0;

};

} // namespace Tgeshka::H2
