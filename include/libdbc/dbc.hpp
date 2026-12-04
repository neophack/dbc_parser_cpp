#ifndef DBC_HPP
#define DBC_HPP

#include <cstddef>
#include <cstdint>
#include <istream>
#include <libdbc/message.hpp>
#include <libdbc/signal.hpp>
#include <regex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Libdbc {

class Parser {
public:
	virtual ~Parser() = default;

	virtual void parse_file(const std::string& file) = 0;
	virtual void parse_file(std::istream& file) = 0;
};

class DbcParser : public Parser {
public:
	DbcParser();

	void parse_file(const std::string& file_name) override;
	void parse_file(std::istream& stream) override;

	const std::string& get_version() const;
	const std::vector<std::string>& get_nodes() const;
	const std::vector<Libdbc::Message>& get_messages() const;
	const Message* get_message_by_id(uint32_t message_id) const;

	Message::ParseSignalsStatus parse_message(uint32_t message_id, const std::vector<uint8_t>& data, std::vector<double>& out_values) const;
	Message::ParseSignalsStatus parse_message(const CanFrame& frame, std::vector<double>& out_values) const;

	const std::vector<std::string>& unused_lines() const;

private:
	std::string version;
	std::vector<std::string> nodes;
	std::vector<Libdbc::Message> messages;
	std::unordered_map<uint32_t, size_t> message_id_to_index;

	std::regex version_re;
	std::regex bit_timing_re;
	std::regex name_space_re;
	std::regex node_re;
	std::regex message_re;
	std::regex value_re;
	std::regex signal_re;
	std::regex value_description_re;

	std::vector<std::string> missed_lines;

	struct Value {
		uint32_t can_id;
		std::string signal_name;
		std::vector<Signal::ValueDescription> value_descriptions;
	};

	// The raw string captures of a SG_ line, shared by the regex parsing path
	// and the hand-rolled fast path (see parse_signal_line_fast in dbc.cpp).
	struct SignalLineFields {
		std::string name;
		std::string multiplex_marker;
		std::string start_bit;
		std::string size;
		std::string byte_order;
		std::string sign;
		std::string factor;
		std::string offset;
		std::string min;
		std::string max;
		std::string unit;
		std::string receivers;
	};

	// The raw string captures of a BO_ line, shared by the regex parsing path
	// and the hand-rolled fast path (see parse_message_line_fast in dbc.cpp).
	struct MessageLineFields {
		std::string can_id;
		std::string name;
		std::string size;
		std::string node;
	};

	void parse_dbc_header(std::istream& file_stream);
	void parse_dbc_nodes(std::istream& file_stream);
	void parse_dbc_messages(const std::vector<std::string>& lines);
	void attach_value_descriptions_to_messages(std::vector<Value>& signal_value);

	void parse_message_line(const std::string& line, const std::smatch& match);
	// Attempts the BO_ line on the hand-rolled fast path first and falls back
	// to message_re; returns true when the line was consumed as a message.
	bool append_message_line(const std::string& line);
	static bool parse_message_line_fast(const std::string& line, MessageLineFields* fields);
	void append_message_line_fields(const std::string& line, const MessageLineFields& fields);
	void parse_signal_line(const std::string& line, const std::smatch& match);
	void append_signal_line_fields(const std::string& line, const SignalLineFields& fields);
	static bool parse_signal_line_fast(const std::string& line, SignalLineFields* fields);
	// Stages of parse_signal_line_fast; each returns false when the line
	// deviates from the canonical layout, which sends the line to signal_re.
	static bool scan_signal_header(const std::string& line, SignalLineFields* fields, size_t& position);
	static bool scan_signal_layout(const std::string& line, SignalLineFields* fields, size_t& position);
	static bool scan_signal_scaling(const std::string& line, SignalLineFields* fields, size_t& position);
	static bool scan_signal_range(const std::string& line, SignalLineFields* fields, size_t& position);
	static bool scan_signal_trailer(const std::string& line, SignalLineFields* fields, size_t& position);
	// Attempts the SG_ line on the hand-rolled fast path first and falls back
	// to signal_re; returns true when the line was consumed as a signal.
	bool append_signal_line(const std::string& line);
	// Hand-rolled fast path for canonical VAL_ lines, mirroring value_re;
	// returns false for anything non-canonical so the caller falls back to
	// the regex.
	static bool append_value_line_fast(const std::string& line, std::vector<Value>& signal_value);
	static bool scan_value_descriptions(const std::string& line, size_t& position, std::vector<std::pair<std::string, std::string>>* raw_pairs);
	static void parse_value_line(const std::string& line, const std::smatch& match, const std::regex& description_re, std::vector<Value>& signal_value);

	static std::string get_extension(const std::string& file_name);
};

}

#endif // DBC_HPP
