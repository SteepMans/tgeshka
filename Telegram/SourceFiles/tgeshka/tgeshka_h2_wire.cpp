/*
This file is part of TGeshka, an unofficial client
based on Telegram Desktop (GPLv3).
*/
#include "tgeshka/tgeshka_h2_wire.h"

#include <algorithm>

namespace Tgeshka::H2 {
namespace {

constexpr auto kTypeHello = std::uint8_t(1);
constexpr auto kTypeData = std::uint8_t(2);
constexpr auto kTypePing = std::uint8_t(3);
constexpr auto kTypePad = std::uint8_t(4);
constexpr auto kTypeRotate = std::uint8_t(5);
constexpr auto kTypeBye = std::uint8_t(6);
constexpr auto kTypeEnd = std::uint8_t(7);

constexpr auto kCompactThreshold = std::size_t(64 * 1024);
constexpr auto kPendingCompactThreshold = std::size_t(256 * 1024);

[[nodiscard]] std::uint64_t BigEndian(const std::uint8_t *data, int count) {
	auto result = std::uint64_t();
	for (auto i = 0; i != count; ++i) {
		result = (result << 8) | data[i];
	}
	return result;
}

class JsonReader final {
public:
	explicit JsonReader(std::string_view text) : _text(text) {
	}

	[[nodiscard]] std::optional<JsonFields> object() {
		auto result = JsonFields();
		skipSpace();
		if (!take('{')) {
			return std::nullopt;
		}
		skipSpace();
		if (take('}')) {
			return result;
		}
		while (true) {
			skipSpace();
			auto name = std::string();
			if (!string(name)) {
				return std::nullopt;
			}
			skipSpace();
			if (!take(':')) {
				return std::nullopt;
			}
			skipSpace();
			if (peek() == '"') {
				auto value = std::string();
				if (!string(value)) {
					return std::nullopt;
				}
				result.strings[name] = std::move(value);
			} else if (peek() == '-' || (peek() >= '0' && peek() <= '9')) {
				auto value = std::int64_t();
				if (!number(value)) {
					return std::nullopt;
				}
				result.numbers[name] = value;
			} else if (!skipValue()) {
				return std::nullopt;
			}
			skipSpace();
			if (take('}')) {
				return result;
			} else if (!take(',')) {
				return std::nullopt;
			}
		}
	}

private:
	[[nodiscard]] char peek() const {
		return (_position < _text.size()) ? _text[_position] : '\0';
	}

	bool take(char c) {
		if (peek() != c) {
			return false;
		}
		++_position;
		return true;
	}

	void skipSpace() {
		while (_position < _text.size()
			&& (_text[_position] == ' '
				|| _text[_position] == '\t'
				|| _text[_position] == '\r'
				|| _text[_position] == '\n')) {
			++_position;
		}
	}

	bool string(std::string &result) {
		if (!take('"')) {
			return false;
		}
		while (_position < _text.size()) {
			const auto c = _text[_position++];
			if (c == '"') {
				return true;
			} else if (c != '\\') {
				result.push_back(c);
				continue;
			} else if (_position >= _text.size()) {
				return false;
			}
			const auto escaped = _text[_position++];
			switch (escaped) {
			case 'n': result.push_back('\n'); break;
			case 't': result.push_back('\t'); break;
			case 'r': result.push_back('\r'); break;
			case 'b': result.push_back('\b'); break;
			case 'f': result.push_back('\f'); break;
			case 'u':
				if (_position + 4 > _text.size()) {
					return false;
				}
				_position += 4;
				result.push_back('?');
				break;
			default: result.push_back(escaped); break;
			}
		}
		return false;
	}

	bool number(std::int64_t &result) {
		const auto negative = take('-');
		auto digits = 0;
		auto value = std::int64_t();
		while (peek() >= '0' && peek() <= '9') {
			if (digits++ < 18) {
				value = value * 10 + (peek() - '0');
			}
			++_position;
		}
		if (!digits) {
			return false;
		}
		result = negative ? -value : value;
		if (take('.')) {
			while (peek() >= '0' && peek() <= '9') {
				++_position;
			}
		}
		if (take('e') || take('E')) {
			if (!take('+')) {
				take('-');
			}
			while (peek() >= '0' && peek() <= '9') {
				++_position;
			}
		}
		return true;
	}

	bool skipValue() {
		const auto c = peek();
		if (c == '"') {
			auto ignored = std::string();
			return string(ignored);
		} else if (c == '{' || c == '[') {
			auto depth = 0;
			while (_position < _text.size()) {
				const auto now = peek();
				if (now == '"') {
					auto ignored = std::string();
					if (!string(ignored)) {
						return false;
					}
					continue;
				}
				++_position;
				if (now == '{' || now == '[') {
					++depth;
				} else if (now == '}' || now == ']') {
					if (!--depth) {
						return true;
					}
				}
			}
			return false;
		}
		const auto start = _position;
		while (_position < _text.size()) {
			const auto now = _text[_position];
			if (now == ',' || now == '}' || now == ']'
				|| now == ' ' || now == '\t' || now == '\r' || now == '\n') {
				break;
			}
			++_position;
		}
		return _position > start;
	}

	std::string_view _text;
	std::size_t _position = 0;

};

} // namespace

std::string Base64Url(const std::uint8_t *data, std::size_t size) {
	static constexpr auto kAlphabet = std::string_view(
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_");
	auto result = std::string();
	result.reserve((size * 4 + 2) / 3);
	auto i = std::size_t();
	for (; i + 3 <= size; i += 3) {
		const auto value = (std::uint32_t(data[i]) << 16)
			| (std::uint32_t(data[i + 1]) << 8)
			| std::uint32_t(data[i + 2]);
		result.push_back(kAlphabet[(value >> 18) & 0x3F]);
		result.push_back(kAlphabet[(value >> 12) & 0x3F]);
		result.push_back(kAlphabet[(value >> 6) & 0x3F]);
		result.push_back(kAlphabet[value & 0x3F]);
	}
	if (const auto left = size - i) {
		const auto value = (std::uint32_t(data[i]) << 16)
			| ((left > 1) ? (std::uint32_t(data[i + 1]) << 8) : 0U);
		result.push_back(kAlphabet[(value >> 18) & 0x3F]);
		result.push_back(kAlphabet[(value >> 12) & 0x3F]);
		if (left > 1) {
			result.push_back(kAlphabet[(value >> 6) & 0x3F]);
		}
	}
	return result;
}

std::vector<Field> DataHeaders(const Bytes &data, std::size_t chunk) {
	const auto encoded = Base64Url(data.data(), data.size());
	auto result = std::vector<Field>();
	for (auto start = std::size_t(); start < encoded.size();) {
		const auto end = std::min(start + chunk, encoded.size());
		result.push_back({
			.name = kDataHeaderPrefix + std::to_string(result.size()),
			.value = encoded.substr(start, end - start),
		});
		start = end;
	}
	return result;
}

double NextDelay(double previous, double cap) {
	return std::min(std::max(previous * 2., 0.2), cap);
}

std::optional<JsonFields> ParseJsonObject(std::string_view json) {
	return JsonReader(json).object();
}

std::optional<Hello> ParseHello(std::string_view json) {
	const auto fields = ParseJsonObject(json);
	if (!fields) {
		return std::nullopt;
	}
	const auto sid = fields->strings.find("sid");
	if (sid == end(fields->strings) || sid->second.empty()) {
		return std::nullopt;
	}
	const auto number = [&](const char *name) {
		const auto i = fields->numbers.find(name);
		return (i != end(fields->numbers)) ? i->second : std::int64_t(0);
	};
	return Hello{
		.version = int(number("v")),
		.sid = sid->second,
		.off = number("off"),
		.window = number("win"),
		.ping = int(number("ping")),
		.rotate = int(number("rotate")),
		.maxAge = int(number("max")),
		.idle = int(number("idle")),
	};
}

void FrameParser::append(const std::uint8_t *data, std::size_t size) {
	if (_start > 0 && _start == _buffer.size()) {
		_buffer.clear();
		_start = 0;
	}
	_buffer.insert(end(_buffer), data, data + size);
}

FrameParser::Result FrameParser::next(Frame &frame) {
	const auto available = _buffer.size() - _start;
	if (available < kFrameHeaderSize) {
		compact();
		return Result::NeedMore;
	}
	const auto header = _buffer.data() + _start;
	const auto type = header[0];
	const auto length = std::size_t(BigEndian(header + 1, 3));
	if (available - kFrameHeaderSize < length) {
		compact();
		return Result::NeedMore;
	}
	const auto payload = header + kFrameHeaderSize;
	_start += kFrameHeaderSize + length;

	frame = Frame();
	switch (type) {
	case kTypeHello: {
		const auto hello = ParseHello(std::string_view(
			reinterpret_cast<const char*>(payload),
			length));
		if (!hello) {
			return Result::Error;
		}
		frame.type = Frame::Type::Hello;
		frame.hello = *hello;
	} break;
	case kTypeData:
		if (length < 8) {
			return Result::Error;
		}
		frame.type = Frame::Type::Data;
		frame.value = std::int64_t(BigEndian(payload, 8));
		frame.data.assign(payload + 8, payload + length);
		break;
	case kTypePing:
		frame.type = Frame::Type::Ping;
		frame.value = (length >= 8) ? std::int64_t(BigEndian(payload, 8)) : 0;
		break;
	case kTypePad:
		frame.type = Frame::Type::Pad;
		break;
	case kTypeRotate:
		frame.type = Frame::Type::Rotate;
		break;
	case kTypeBye:
		frame.type = Frame::Type::Bye;
		frame.reason.assign(
			reinterpret_cast<const char*>(payload),
			length);
		break;
	case kTypeEnd:
		frame.type = Frame::Type::End;
		if (length >= 2) {
			frame.code = int(BigEndian(payload, 2));
			frame.reason.assign(
				reinterpret_cast<const char*>(payload + 2),
				length - 2);
		}
		break;
	default:
		frame.type = Frame::Type::Unknown;
		frame.code = type;
		break;
	}
	return Result::Frame;
}

std::size_t FrameParser::buffered() const {
	return _buffer.size() - _start;
}

void FrameParser::compact() {
	if (_start > kCompactThreshold) {
		_buffer.erase(begin(_buffer), begin(_buffer) + _start);
		_start = 0;
	}
}

Receiver::Outcome Receiver::accept(
		std::int64_t offset,
		std::size_t size,
		std::size_t &skip) {
	if (offset > _received) {
		return Outcome::Gap;
	}
	const auto till = offset + std::int64_t(size);
	if (till <= _received) {
		return Outcome::Duplicate;
	}
	skip = std::size_t(_received - offset);
	_received = till;
	return Outcome::Fresh;
}

void Acks::confirmed(std::int64_t value) {
	acked = std::max(acked, value);
}

bool Acks::isDue(std::int64_t received, std::int64_t window) const {
	return !inFlight
		&& (received - acked >= std::max(window / 4, std::int64_t(1)));
}

bool Acks::isIdleDue(std::int64_t received) const {
	return !inFlight && (received > acked);
}

UpQueue::UpQueue(int maxInFlight, std::size_t pieceSize)
: _maxInFlight(std::max(maxInFlight, 1))
, _pieceSize(std::max(pieceSize, std::size_t(1))) {
}

void UpQueue::enqueue(const std::uint8_t *data, std::size_t size) {
	if (!size) {
		return;
	}
	if (_pendingStart > 0 && _pendingStart == _pending.size()) {
		_pending.clear();
		_pendingStart = 0;
	}
	_pending.insert(end(_pending), data, data + size);
}

std::optional<UpQueue::Piece> UpQueue::take() {
	if (int(_inFlight.size()) >= _maxInFlight || !pendingBytes()) {
		return std::nullopt;
	}
	const auto count = std::min(_pieceSize, pendingBytes());
	const auto from = begin(_pending) + _pendingStart;
	auto result = Piece{
		.seq = _nextSeq++,
		.data = Bytes(from, from + count),
	};
	_pendingStart += count;
	if (_pendingStart == _pending.size()) {
		_pending.clear();
		_pendingStart = 0;
	} else if (_pendingStart > kPendingCompactThreshold) {
		_pending.erase(begin(_pending), begin(_pending) + _pendingStart);
		_pendingStart = 0;
	}
	_inFlight.emplace(result.seq);
	return result;
}

void UpQueue::accepted(std::uint64_t seq) {
	_inFlight.erase(seq);
}

std::size_t UpQueue::pendingBytes() const {
	return _pending.size() - _pendingStart;
}

std::size_t UpQueue::inFlight() const {
	return _inFlight.size();
}

bool UpQueue::empty() const {
	return !pendingBytes() && _inFlight.empty();
}

std::optional<int> DownState::beginAttempt() {
	if (_attempt) {
		return std::nullopt;
	}
	_attempt = ++_lastId;
	_reopening = true;
	return _attempt;
}

bool DownState::helloReceived(int id) {
	if (_attempt != id) {
		return false;
	}
	_attempt = std::nullopt;
	_reopening = false;
	_current = id;
	return true;
}

void DownState::attemptFailed(int id) {
	if (_attempt == id) {
		_attempt = std::nullopt;
	}
}

bool DownState::mayReopen(int id) const {
	return !_reopening && (_current == id);
}

} // namespace Tgeshka::H2
