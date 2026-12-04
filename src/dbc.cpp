#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <exception>
#include <fstream>
#include <istream>
#include <libdbc/dbc.hpp>
#include <libdbc/exceptions/error.hpp>
#include <libdbc/message.hpp>
#include <libdbc/signal.hpp>
#include <libdbc/utils/utils.hpp>
#include <regex>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace Libdbc {

#ifdef _WIN32
// std::ifstream(const char*) on Windows converts the path through the
// process's current ANSI code page, not UTF-8. file_name is expected to be
// UTF-8 encoded (as it is everywhere else this library runs), so a path
// containing e.g. Chinese characters would silently get mangled into a
// nonexistent path and fail to open. Converting to UTF-16 ourselves and
// opening with the (non-standard, but widely supported) wchar_t* overload
// avoids that.
static std::wstring utf8_path_to_wide(const std::string& utf8) {
	if (utf8.empty()) {
		return std::wstring();
	}

	int size = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
	if (size <= 0) {
		return std::wstring();
	}

	std::wstring wide(static_cast<size_t>(size), L'\0');
	MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), &wide[0], size);
	return wide;
}
#endif

const auto floatPattern = "(-?\\d+\\.?(\\d+)?)"; // Can be negative

const auto signalIdentifierPattern = "(SG_)";
const auto namePattern = "(\\w+)";
const auto bitStartPattern = "(\\d+)"; // Cannot be negative
const auto lengthPattern = "(\\d+)"; // Cannot be negative
const auto byteOrderPattern = "([0-1])";
const auto signPattern = "(\\+|\\-)";
const auto scalePattern = "(\\d+\\.?(\\d+)?)"; // Non negative float
const auto offsetPattern = floatPattern;
// NOLINTNEXTLINE -- Disable warning for runtime initialization and can throw. Can't fix until newer c++ version with constexpr
const auto offsetScalePattern = std::string("\\(") + scalePattern + "\\," + offsetPattern + "\\)";
const auto minPattern = floatPattern;
const auto maxPattern = floatPattern;
// NOLINTNEXTLINE -- Disable warning for runtime initialization and can throw. Can't fix until newer c++ version with constexpr
const auto minMaxPattern = std::string("\\[") + minPattern + "\\|" + maxPattern + "\\]";
const auto unitPattern = "\"(.*)\""; // Random string
const auto receiverPattern = "([\\w\\,]+|Vector__XXX)*";
const auto multiplexPattern = "(?:\\s(m\\d+|M))?"; // Optional multiplexor (M) or multiplexed member (m<N>) marker; group 3 captures the marker
const auto whiteSpace = "\\s";

constexpr unsigned SIGNAL_NAME_GROUP = 2;
constexpr unsigned SIGNAL_MULTIPLEX_GROUP = 3;
constexpr unsigned SIGNAL_START_BIT_GROUP = 4;
constexpr unsigned SIGNAL_SIZE_GROUP = 5;
constexpr unsigned SIGNAL_ENDIAN_GROUP = 6;
constexpr unsigned SIGNAL_SIGNED_GROUP = 7;
constexpr unsigned SIGNAL_FACTOR_GROUP = 8;
constexpr unsigned SIGNAL_OFFSET_GROUP = 10;
constexpr unsigned SIGNAL_MIN_GROUP = 12;
constexpr unsigned SIGNAL_MAX_GROUP = 14;
constexpr unsigned SIGNAL_UNIT_GROUP = 16;
constexpr unsigned SIGNAL_RECEIVER_GROUP = 17;

// std::regex on libstdc++ backtracks recursively; an unmatched line with a long run of
// word characters can recurse deep enough to overflow the stack. No legitimate DBC line
// approaches this length, so lines beyond it are treated as unparseable without ever
// reaching the regex engine.
constexpr size_t MAX_MATCHABLE_LINE_LENGTH = 1000;

constexpr uint64_t MAX_MESSAGE_SIZE_BYTES = 255;
constexpr uint32_t MAX_SIGNAL_SIZE_BITS = 64;

constexpr unsigned MESSAGE_ID_GROUP = 2;
constexpr unsigned MESSAGE_NAME_GROUP = 3;
constexpr unsigned MESSAGE_SIZE_GROUP = 4;
constexpr unsigned MESSAGE_NODE_GROUP = 5;

namespace {
// Converts a numeric regex capture to uint64_t. std::stoul would throw
// std::out_of_range / std::invalid_argument, which are not part of this
// library's exception hierarchy, so any malformed number is reported as a
// DbcFileParseError instead.
uint64_t to_uint(const std::string& text, const std::string& line, const char* field) {
	try {
		size_t pos = 0;
		const uint64_t value = std::stoull(text, &pos);
		if (pos != text.size() || text.find('-') != std::string::npos) {
			throw std::invalid_argument(text);
		}
		return value;
	} catch (const std::exception&) {
		throw DbcFileParseError(line, std::string("Failed to parse ") + field + " value (\"" + text + "\").");
	}
}

// ASCII-only character classification for the SG_ fast path below. It must
// mirror the ECMAScript regex classes (\s, \d, \w) exactly, so the standard
// <cctype> functions are deliberately avoided: std::isspace / std::isalnum
// are locale dependent, while the parser's regexes always run under the
// classic locale.
bool is_regex_space(char character) {
	return character == ' ' || character == '\t' || character == '\n' || character == '\v' || character == '\f' || character == '\r';
}

bool is_regex_digit(char character) {
	return character >= '0' && character <= '9';
}

bool is_regex_word(char character) {
	return is_regex_digit(character) || (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') || character == '_';
}

bool expect_char(const std::string& line, size_t& position, char expected) {
	if (position >= line.size() || line[position] != expected) {
		return false;
	}
	++position;
	return true;
}

bool expect_literal(const std::string& line, size_t& position, const std::string& literal) {
	for (size_t offset = 0; offset < literal.size(); ++offset) {
		if (!expect_char(line, position, literal[offset])) {
			return false;
		}
	}
	return true;
}

bool expect_one_space(const std::string& line, size_t& position) {
	if (position >= line.size() || !is_regex_space(line[position])) {
		return false;
	}
	++position;
	return true;
}

// Scans one or more digits, copying them into the (regex capture equivalent)
// output string. Returns false when the first character is not a digit.
bool scan_digits(const std::string& line, size_t& position, std::string* digits) {
	const size_t begin = position;
	while (position < line.size() && is_regex_digit(line[position])) {
		++position;
	}
	if (position == begin) {
		return false;
	}
	*digits = line.substr(begin, position - begin);
	return true;
}

bool scan_word(const std::string& line, size_t& position, std::string* word) {
	const size_t begin = position;
	while (position < line.size() && is_regex_word(line[position])) {
		++position;
	}
	if (position == begin) {
		return false;
	}
	*word = line.substr(begin, position - begin);
	return true;
}

// Matches \d+\.?(\d+)? - one or more digits, an optional single decimal
// point, then optionally more digits ("1", "1.", and "1.5" are all valid,
// exactly as for the regex captures). No sign is accepted here; the signed
// variant below adds the optional leading '-'.
bool scan_number(const std::string& line, size_t& position, std::string* number) {
	if (!scan_digits(line, position, number)) {
		return false;
	}
	if (position < line.size() && line[position] == '.') {
		++position;
		*number += '.';
		std::string fraction;
		if (scan_digits(line, position, &fraction)) {
			*number += fraction;
		}
	}
	return true;
}

bool scan_signed_number(const std::string& line, size_t& position, std::string* number) {
	if (position < line.size() && line[position] == '-') {
		++position;
		if (!scan_number(line, position, number)) {
			return false;
		}
		*number = "-" + *number;
		return true;
	}
	return scan_number(line, position, number);
}

// Matches the optional (m\d+|M) multiplexing marker. The caller has already
// ruled out the "no marker" case by inspecting the next character.
bool scan_multiplex_marker(const std::string& line, size_t& position, std::string* marker) {
	if (position >= line.size()) {
		return false;
	}
	if (line[position] == 'M') {
		*marker = "M";
		++position;
		return true;
	}
	if (line[position] != 'm') {
		return false;
	}
	++position;
	*marker = "m";
	std::string value;
	if (!scan_digits(line, position, &value)) {
		return false;
	}
	*marker += value;
	return true;
}

// Matches "(.*)" for the common case of a unit containing no embedded quote
// character, which makes the greedy capture unambiguous. Anything else falls
// back to the regex.
bool scan_quoted_unit(const std::string& line, size_t& position, std::string* unit) {
	if (!expect_char(line, position, '"')) {
		return false;
	}
	const size_t begin = position;
	while (position < line.size() && line[position] != '"') {
		++position;
	}
	if (position >= line.size()) {
		return false;
	}
	for (size_t rest = position + 1; rest < line.size(); ++rest) {
		if (line[rest] == '"') {
			return false;
		}
	}
	*unit = line.substr(begin, position - begin);
	++position;
	return true;
}
}

// Hand-rolled equivalent of matching signal_re against a SG_ line, for the
// canonical single-space layout that virtually every real dbc file uses.
// std::regex is by far the dominant cost of parsing large files on MSVC
// debug builds (roughly an order of magnitude slower than release), so the
// hot well-formed lines skip it entirely.
//
// The function accepts a strict subset of what signal_re accepts and returns
// false for everything else (ambiguous or exotic layouts), letting the
// caller fall back to the regex - so any line both paths accept is parsed
// into identical fields.
bool Libdbc::DbcParser::parse_signal_line_fast(const std::string& line, SignalLineFields* fields) {
	size_t position = 0;

	if (!scan_signal_header(line, fields, position)) {
		return false;
	}
	if (!scan_signal_layout(line, fields, position)) {
		return false;
	}
	if (!scan_signal_scaling(line, fields, position)) {
		return false;
	}
	if (!scan_signal_range(line, fields, position)) {
		return false;
	}
	return scan_signal_trailer(line, fields, position);
}

// "\s SG_ \s name \s [ marker \s ] :" - the identifier part of the line,
// including the optional (m\d+|M) multiplexing marker.
bool Libdbc::DbcParser::scan_signal_header(const std::string& line, SignalLineFields* fields, size_t& position) {
	if (!expect_one_space(line, position)) {
		return false;
	}
	if (!expect_char(line, position, 'S') || !expect_char(line, position, 'G') || !expect_char(line, position, '_')) {
		return false;
	}
	if (!expect_one_space(line, position)) {
		return false;
	}
	if (!scan_word(line, position, &fields->name)) {
		return false;
	}

	// The multiplexing marker is optional: after the space that follows the
	// name, either ":" comes directly, or an (m\d+|M) marker, another space,
	// and then the ":".
	if (!expect_one_space(line, position)) {
		return false;
	}
	if (position < line.size() && line[position] != ':') {
		if (!scan_multiplex_marker(line, position, &fields->multiplex_marker)) {
			return false;
		}
		if (!expect_one_space(line, position)) {
			return false;
		}
	}
	return expect_char(line, position, ':');
}

// "\s start|size@order sign" - the raw bit layout of the signal.
bool Libdbc::DbcParser::scan_signal_layout(const std::string& line, SignalLineFields* fields, size_t& position) {
	if (!expect_one_space(line, position)) {
		return false;
	}
	if (!scan_digits(line, position, &fields->start_bit) || !expect_char(line, position, '|')) {
		return false;
	}
	if (!scan_digits(line, position, &fields->size) || !expect_char(line, position, '@')) {
		return false;
	}
	if (!expect_char(line, position, '0') && !expect_char(line, position, '1')) {
		return false;
	}
	fields->byte_order = line.substr(position - 1, 1);
	if (!expect_char(line, position, '+') && !expect_char(line, position, '-')) {
		return false;
	}
	fields->sign = line.substr(position - 1, 1);
	return true;
}

// "\s (factor,offset)" - the scaling of the raw value. The factor must be
// non negative, the offset may be negative.
bool Libdbc::DbcParser::scan_signal_scaling(const std::string& line, SignalLineFields* fields, size_t& position) {
	if (!expect_one_space(line, position)) {
		return false;
	}
	if (!expect_char(line, position, '(') || !scan_number(line, position, &fields->factor) || !expect_char(line, position, ',')) {
		return false;
	}
	return scan_signed_number(line, position, &fields->offset) && expect_char(line, position, ')');
}

// "\s [min|max]" - the physical range of the signal.
bool Libdbc::DbcParser::scan_signal_range(const std::string& line, SignalLineFields* fields, size_t& position) {
	if (!expect_one_space(line, position)) {
		return false;
	}
	if (!expect_char(line, position, '[') || !scan_signed_number(line, position, &fields->min) || !expect_char(line, position, '|')) {
		return false;
	}
	return scan_signed_number(line, position, &fields->max) && expect_char(line, position, ']');
}

// "\s "unit" \s receivers" - the quoted unit string followed by the
// comma-separated receiver list.
bool Libdbc::DbcParser::scan_signal_trailer(const std::string& line, SignalLineFields* fields, size_t& position) {
	if (!expect_one_space(line, position)) {
		return false;
	}
	if (!scan_quoted_unit(line, position, &fields->unit)) {
		return false;
	}
	if (!expect_one_space(line, position)) {
		return false;
	}

	// receiver_re equivalent: "([\w\,]+|Vector__XXX)*" greedily captures the
	// longest run of word characters and commas (possibly empty) and leaves
	// anything beyond it unmatched.
	const size_t receivers_begin = position;
	while (position < line.size() && (is_regex_word(line[position]) || line[position] == ',')) {
		++position;
	}
	fields->receivers = line.substr(receivers_begin, position - receivers_begin);
	return true;
}

DbcParser::DbcParser()
	: version_re("^(VERSION)\\s\"(.*)\"")
	, bit_timing_re("^(BS_)\\s*:")
	, name_space_re("^(NS_)\\s\\:")
	, node_re("^(BU_:)\\s?((?:[\\w]+?\\s?)*)?")
	, message_re("^(BO_)\\s(\\d+)\\s(\\w+)\\s*\\:\\s*(\\d+)\\s(\\w+|Vector__XXX)")
	, value_re("^(VAL_)\\s(\\d+)\\s(\\w+)((?:\\s(\\d+)\\s\"([^\"]*)\")+)\\s;$")
	, signal_re(std::string("^") + whiteSpace + signalIdentifierPattern + whiteSpace + namePattern + multiplexPattern + whiteSpace + "\\:" + whiteSpace
				+ bitStartPattern + "\\|" + lengthPattern + "\\@" + byteOrderPattern + signPattern + whiteSpace + offsetScalePattern + whiteSpace
				+ minMaxPattern + whiteSpace + unitPattern + whiteSpace + receiverPattern)
	// Used by parse_value_line to split the descriptions of a VAL_ line into
	// (number, text) pairs; compiled once instead of once per line.
	, value_description_re("\\s(\\d+)\\s\"([^\"]*)\"") {
}

void DbcParser::parse_file(std::istream& stream) {
	std::string line;
	std::vector<std::string> lines;

	messages.clear();
	message_id_to_index.clear();

	parse_dbc_header(stream);
	parse_dbc_nodes(stream);

	while (!stream.eof()) {
		Utils::StreamHandler::get_next_non_blank_line(stream, line);
		lines.push_back(line);
	}

	parse_dbc_messages(lines);
}

void DbcParser::parse_file(const std::string& file_name) {
	auto extension = get_extension(file_name);
	if (extension != ".dbc") {
		throw NonDbcFileFormatError(file_name, extension);
	}

#ifdef _WIN32
	std::ifstream stream(utf8_path_to_wide(file_name).c_str());
#else
	std::ifstream stream(file_name.c_str());
#endif
	if (!stream.is_open()) {
		throw DbcFileCouldNotBeOpened(file_name);
	}

	parse_file(stream);
}

std::string DbcParser::get_extension(const std::string& file_name) {
	std::size_t dot = file_name.find_last_of(".");
	if (dot != std::string::npos) {
		return file_name.substr(dot, file_name.size() - dot);
	}

	return "";
}

const std::string& DbcParser::get_version() const {
	return version;
}

const std::vector<std::string>& DbcParser::get_nodes() const {
	return nodes;
}

const std::vector<Libdbc::Message>& DbcParser::get_messages() const {
	return messages;
}

const Message* DbcParser::get_message_by_id(uint32_t message_id) const {
	auto iter = message_id_to_index.find(message_id);
	if (iter != message_id_to_index.end()) {
		return &messages[iter->second];
	}
	return nullptr;
}

Message::ParseSignalsStatus DbcParser::parse_message(const uint32_t message_id, const std::vector<uint8_t>& data, std::vector<double>& out_values) const {
	auto iter = message_id_to_index.find(message_id);
	if (iter != message_id_to_index.end()) {
		return messages[iter->second].parse_signals(data, out_values);
	}
	return Message::ParseSignalsStatus::ErrorUnknownID;
}

Message::ParseSignalsStatus DbcParser::parse_message(const CanFrame& frame, std::vector<double>& out_values) const {
	auto iter = message_id_to_index.find(frame.id);
	if (iter != message_id_to_index.end()) {
		return messages[iter->second].parse_signals(frame, out_values);
	}
	return Message::ParseSignalsStatus::ErrorUnknownID;
}

void DbcParser::parse_dbc_header(std::istream& file_stream) {
	std::string line;
	std::smatch match;

	// Some DBC exporters (e.g. Vector CANdb++ / Mentor Graphics) prepend a
	// "// ..." comment banner before the VERSION line. That's not part of
	// the DBC grammar, but skip it (and any blank lines) rather than
	// failing outright, since these files are otherwise well-formed.
	for (;;) {
		Utils::StreamHandler::get_line(file_stream, line);
		if (file_stream.eof() || (!line.empty() && Utils::String::trim(line).rfind("//", 0) != 0)) {
			break;
		}
	}

	std::regex_search(line, match, version_re);

	if (match.empty()) {
		throw DbcFileIsMissingVersion(line);
	}

	version = match.str(2);

	Utils::StreamHandler::get_next_non_blank_line(file_stream, line);
	Utils::StreamHandler::skip_to_next_blank_line(file_stream, line);
	Utils::StreamHandler::get_next_non_blank_line(file_stream, line);

	if (!std::regex_search(line, match, bit_timing_re)) {
		throw DbcFileIsMissingBitTiming(line);
	}
}

void DbcParser::parse_dbc_nodes(std::istream& file_stream) {
	std::string line;
	std::smatch match;

	Utils::StreamHandler::get_next_non_blank_line(file_stream, line);

	std::regex_search(line, match, node_re);

	if (match.length() > 2) {
		std::string node = match.str(2);
		Utils::String::split(node, nodes);
	}
}

void DbcParser::parse_message_line(const std::string& line, const std::smatch& match) {
	MessageLineFields fields;
	fields.can_id = match.str(MESSAGE_ID_GROUP);
	fields.name = match.str(MESSAGE_NAME_GROUP);
	fields.size = match.str(MESSAGE_SIZE_GROUP);
	fields.node = match.str(MESSAGE_NODE_GROUP);

	append_message_line_fields(line, fields);
}

void DbcParser::append_message_line_fields(const std::string& line, const MessageLineFields& fields) {
	uint32_t message_id = static_cast<uint32_t>(to_uint(fields.can_id, line, "message id"));
	const uint64_t message_size = to_uint(fields.size, line, "message size");
	if (message_size > MAX_MESSAGE_SIZE_BYTES) {
		throw DbcFileParseError(line,
								"Message \"" + fields.name + "\" has an unsupported size (" + std::to_string(message_size) + "); expected at most 255 bytes.");
	}
	uint8_t size = static_cast<uint8_t>(message_size);

	Message msg(message_id, fields.name, size, fields.node);

	message_id_to_index[message_id] = messages.size();
	messages.push_back(msg);
}

// Hand-rolled equivalent of matching message_re against a BO_ line in the
// canonical layout: "\s*" allows any amount of whitespace (including none)
// around the colon, and like the regex the line may continue past the node
// name. Returns false for anything else so the caller falls back to the
// regex.
bool DbcParser::parse_message_line_fast(const std::string& line, MessageLineFields* fields) {
	size_t position = 0;

	if (!expect_literal(line, position, "BO_") || !expect_one_space(line, position)) {
		return false;
	}
	if (!scan_digits(line, position, &fields->can_id) || !expect_one_space(line, position) || !scan_word(line, position, &fields->name)) {
		return false;
	}
	while (position < line.size() && is_regex_space(line[position])) {
		++position;
	}
	if (!expect_char(line, position, ':')) {
		return false;
	}
	while (position < line.size() && is_regex_space(line[position])) {
		++position;
	}
	return scan_digits(line, position, &fields->size) && expect_one_space(line, position) && scan_word(line, position, &fields->node);
}

bool DbcParser::append_message_line(const std::string& line) {
	MessageLineFields fields;
	if (parse_message_line_fast(line, &fields)) {
		append_message_line_fields(line, fields);
		return true;
	}

	std::smatch match;
	if (std::regex_search(line, match, message_re)) {
		parse_message_line(line, match);
		return true;
	}
	return false;
}

void DbcParser::parse_signal_line(const std::string& line, const std::smatch& match) {
	SignalLineFields fields;
	fields.name = match.str(SIGNAL_NAME_GROUP);
	fields.multiplex_marker = match.str(SIGNAL_MULTIPLEX_GROUP);
	fields.start_bit = match.str(SIGNAL_START_BIT_GROUP);
	fields.size = match.str(SIGNAL_SIZE_GROUP);
	fields.byte_order = match.str(SIGNAL_ENDIAN_GROUP);
	fields.sign = match.str(SIGNAL_SIGNED_GROUP);
	fields.factor = match.str(SIGNAL_FACTOR_GROUP);
	fields.offset = match.str(SIGNAL_OFFSET_GROUP);
	fields.min = match.str(SIGNAL_MIN_GROUP);
	fields.max = match.str(SIGNAL_MAX_GROUP);
	fields.unit = match.str(SIGNAL_UNIT_GROUP);
	fields.receivers = match.str(SIGNAL_RECEIVER_GROUP);

	append_signal_line_fields(line, fields);
}

void DbcParser::append_signal_line_fields(const std::string& line, const SignalLineFields& fields) {
	// Multiplexing markers: "M" marks the multiplexor signal, "m<N>" marks
	// a member signal that is only active when the multiplexor value is N.
	bool is_multiplexed = false;
	bool is_multiplexor = false;
	int32_t multiplex_value = -1;
	if (fields.multiplex_marker == "M") {
		is_multiplexor = true;
	} else if (!fields.multiplex_marker.empty()) {
		is_multiplexed = true;
		multiplex_value = static_cast<int32_t>(to_uint(fields.multiplex_marker.substr(1), line, "multiplex value"));
	}

	uint32_t start_bit = static_cast<uint32_t>(to_uint(fields.start_bit, line, "signal start bit"));
	uint32_t size = static_cast<uint32_t>(to_uint(fields.size, line, "signal size"));
	if (size < 1 || size > MAX_SIGNAL_SIZE_BITS) {
		// Some vendor exports (e.g. raw BLE/UWB payload messages) use a
		// single signal spanning the whole message as an undissected
		// blob, well past the 64 bits this library can decode into a
		// double. Skip just that signal instead of failing the whole
		// file, consistent with the MAX_MATCHABLE_LINE_LENGTH skip above.
		missed_lines.push_back(line);
		return;
	}
	bool is_bigendian = (to_uint(fields.byte_order, line, "signal byte order") == 0);
	bool is_signed = (fields.sign == "-");

	double factor = 0;
	double offset = 0;
	double min = 0;
	double max = 0;
	if (!Utils::String::try_convert_to_double(fields.factor, factor) || !Utils::String::try_convert_to_double(fields.offset, offset)
		|| !Utils::String::try_convert_to_double(fields.min, min) || !Utils::String::try_convert_to_double(fields.max, max)) {
		throw DbcFileParseError(line, "Failed to parse a numeric field of signal \"" + fields.name + "\".");
	}

	std::vector<std::string> receivers;
	Utils::String::split(fields.receivers, receivers, ',');

	Signal sig(fields.name, is_multiplexed, start_bit, size, is_bigendian, is_signed, factor, offset, min, max, fields.unit, receivers);
	sig.is_multiplexor = is_multiplexor;
	sig.multiplex_value = multiplex_value;
	messages.back().append_signal(sig);
}

bool DbcParser::append_signal_line(const std::string& line) {
	SignalLineFields fields;
	if (parse_signal_line_fast(line, &fields)) {
		append_signal_line_fields(line, fields);
		return true;
	}

	std::smatch match;
	if (std::regex_search(line, match, signal_re)) {
		parse_signal_line(line, match);
		return true;
	}
	return false;
}

void DbcParser::parse_value_line(const std::string& line, const std::smatch& match, const std::regex& description_re, std::vector<Value>& signal_value) {
	uint32_t message_id = static_cast<uint32_t>(to_uint(match.str(2), line, "value description message id"));
	std::string signal_name = match.str(3);

	// Loop over the rest of the descriptions
	std::string rest_of_descriptions = match.str(4);

	std::sregex_iterator desc_iter(rest_of_descriptions.begin(), rest_of_descriptions.end(), description_re);
	std::sregex_iterator desc_end = std::sregex_iterator();

	std::vector<Signal::ValueDescription> values{};
	for (std::sregex_iterator i = desc_iter; i != desc_end; ++i) {
		std::smatch desc_match = *desc_iter;
		uint32_t number = static_cast<uint32_t>(to_uint(desc_match.str(1), line, "value description number"));
		std::string text = desc_match.str(2);

		values.push_back(Signal::ValueDescription{number, text});
		++desc_iter;
	}

	signal_value.push_back(Value{message_id, signal_name, values});
}

void DbcParser::parse_dbc_messages(const std::vector<std::string>& lines) {
	std::smatch match;

	std::vector<Value> signal_value;

	for (const auto& line : lines) {
		if (line.length() > MAX_MATCHABLE_LINE_LENGTH) {
			missed_lines.push_back(line);
			continue;
		}

		// message_re, signal_re, and value_re each require a distinct literal prefix
		// ("BO_", "<one whitespace char>SG_", "VAL_"), so at most one of the three can
		// ever match a given line. Checking the cheap prefix first avoids running the
		// other two (expensive, especially on libstdc++'s backtracking std::regex)
		// against lines that could never match them.
		const bool could_be_message = line.compare(0, 3, "BO_") == 0;
		const bool could_be_signal = line.size() >= 4 && std::isspace(static_cast<unsigned char>(line[0])) != 0 && line.compare(1, 3, "SG_") == 0;
		const bool could_be_value = line.compare(0, 4, "VAL_") == 0;

		if (could_be_message && append_message_line(line)) {
			continue;
		}

		if (could_be_signal && !messages.empty() && append_signal_line(line)) {
			continue;
		}

		if (could_be_value && !messages.empty()) {
			if (append_value_line_fast(line, signal_value)) {
				continue;
			}
			if (std::regex_search(line, match, value_re)) {
				parse_value_line(line, match, value_description_re, signal_value);
				continue;
			}
		}

		if (line.length() > 0) {
			missed_lines.push_back(line);
		}
	}

	attach_value_descriptions_to_messages(signal_value);
}

void DbcParser::attach_value_descriptions_to_messages(std::vector<Value>& signal_value) {
	// Grouping by CAN id keeps this linear instead of scanning all messages
	// for every collected line (quadratic). Erasing each matched group makes
	// duplicate message ids keep attaching to the first message only, as the
	// previous linear scan did with its break.
	std::unordered_map<uint32_t, std::vector<size_t>> value_indexes_by_can_id;
	for (size_t index = 0; index < signal_value.size(); ++index) {
		value_indexes_by_can_id[signal_value[index].can_id].push_back(index);
	}

	for (auto& msg : messages) {
		const auto group_iter = value_indexes_by_can_id.find(msg.id());
		if (group_iter == value_indexes_by_can_id.end()) {
			continue;
		}
		for (const size_t value_index : group_iter->second) {
			const Value& signal = signal_value[value_index];
			msg.add_value_description(signal.signal_name, signal.value_descriptions);
		}
		value_indexes_by_can_id.erase(group_iter);
	}
}

bool DbcParser::scan_value_descriptions(const std::string& line, size_t& position, std::vector<std::pair<std::string, std::string>>* raw_pairs) {
	// The whitespace separating the descriptions is shared with the "\s;"
	// terminator, so a pair is only attempted when the space is followed by a
	// digit (the description numbers cannot carry a sign).
	while (position + 1 < line.size() && is_regex_space(line[position]) && is_regex_digit(line[position + 1])) {
		++position;
		std::string number_text;
		if (!scan_digits(line, position, &number_text)) {
			return false;
		}
		if (!expect_one_space(line, position) || !expect_char(line, position, '"')) {
			return false;
		}
		const size_t text_begin = position;
		while (position < line.size() && line[position] != '"') {
			++position;
		}
		if (position >= line.size()) {
			return false;
		}
		const std::string text = line.substr(text_begin, position - text_begin);
		++position;
		raw_pairs->push_back(std::make_pair(number_text, text));
	}
	return true;
}

bool DbcParser::append_value_line_fast(const std::string& line, std::vector<Value>& signal_value) {
	size_t position = 0;
	if (!expect_literal(line, position, "VAL_") || !expect_one_space(line, position)) {
		return false;
	}

	std::string can_id_text;
	std::string signal_name;
	if (!scan_digits(line, position, &can_id_text) || !expect_one_space(line, position) || !scan_word(line, position, &signal_name)) {
		return false;
	}

	// Only the raw captures are collected while validating the line shape;
	// like the regex path, the numeric conversion happens afterwards, so a
	// line that fails validation never produces a conversion error.
	std::vector<std::pair<std::string, std::string>> raw_pairs;
	if (!scan_value_descriptions(line, position, &raw_pairs) || !expect_one_space(line, position) || !expect_char(line, position, ';')) {
		return false;
	}
	if (position != line.size() || raw_pairs.empty()) {
		return false;
	}

	// Same conversion order as parse_value_line: message id first, then the
	// description numbers in line order.
	const uint32_t message_id = static_cast<uint32_t>(to_uint(can_id_text, line, "value description message id"));

	std::vector<Signal::ValueDescription> values{};
	values.reserve(raw_pairs.size());
	for (const auto& raw_pair : raw_pairs) {
		const uint32_t number = static_cast<uint32_t>(to_uint(raw_pair.first, line, "value description number"));
		values.push_back(Signal::ValueDescription{number, raw_pair.second});
	}

	signal_value.push_back(Value{message_id, signal_name, values});
	return true;
}

const std::vector<std::string>& DbcParser::unused_lines() const {
	return missed_lines;
}

}
