#include "parse_content.hpp"
#include "parser_registry.hpp"
#include "file_utils.hpp"
#include "content_extraction.hpp"
#include "../parsers/tool_outputs/regexp_parser.hpp"
#include "../parsers/config_based/config_parser.hpp"
#include <algorithm>
#include <sstream>

namespace duckdb {

const char *const kBuildMergeFormat = "build_merge";

// Build formats, highest priority first. An event from a later format is dropped when
// its line range overlaps an event kept from an earlier one: gcc_text reports the
// compiler's own diagnostic, make_error and cmake_build report the wrapper's line.
static const char *const BUILD_MERGE_FORMATS[] = {"gcc_text", "make_error", "cmake_build"};

static bool IsBuildMergeMember(const std::string &format_name) {
	for (auto *fmt : BUILD_MERGE_FORMATS) {
		if (format_name == fmt) {
			return true;
		}
	}
	return false;
}

// Merge per-format events in priority order. Events of one format are never dropped
// against each other. Events without a line range are kept. Result is in log order.
static std::vector<ValidationEvent> MergeBuildEvents(std::vector<std::vector<ValidationEvent>> &per_format) {
	std::vector<ValidationEvent> kept;
	// covered[n] is true when a kept event from a higher-priority format spans line n.
	// A bitmap keeps the merge linear in the number of lines, not events x events.
	std::vector<bool> covered;
	auto range_end = [](const ValidationEvent &e) {
		return e.log_line_end >= e.log_line_start ? e.log_line_end : e.log_line_start;
	};
	for (auto &events : per_format) {
		std::vector<ValidationEvent> added;
		for (auto &event : events) {
			bool overlaps = false;
			if (event.log_line_start >= 0) {
				auto last = static_cast<size_t>(range_end(event));
				for (auto n = static_cast<size_t>(event.log_line_start); n <= last && n < covered.size(); n++) {
					if (covered[n]) {
						overlaps = true;
						break;
					}
				}
			}
			if (!overlaps) {
				added.push_back(std::move(event));
			}
		}
		for (auto &event : added) {
			if (event.log_line_start >= 0) {
				auto last = static_cast<size_t>(range_end(event));
				if (last >= covered.size()) {
					covered.resize(last + 1, false);
				}
				for (auto n = static_cast<size_t>(event.log_line_start); n <= last; n++) {
					covered[n] = true;
				}
			}
			kept.push_back(std::move(event));
		}
	}
	std::stable_sort(kept.begin(), kept.end(), [](const ValidationEvent &a, const ValidationEvent &b) {
		return a.log_line_start < b.log_line_start;
	});
	return kept;
}

// An explicit github_actions or make_error run also reports the compiler diagnostics
// inside the step or the make run (#88). They follow the wrapper's events, which keep
// their ids and order; ids continue from the wrapper's last id, in line order.
static bool AddsCompilerDiagnostics(const std::string &format_name) {
	return format_name == "github_actions" || format_name == "make_error";
}

// Drop the "YYYY-MM-DDTHH:MM:SS[.f...]Z " prefix that GitHub Actions puts on each line,
// and any ##[error]/##[warning] marker, so gcc_text sees "file:line:col". Line count and order are unchanged.
static std::string StripActionsTimestamps(const std::string &content) {
	std::string out;
	out.reserve(content.size());
	size_t pos = 0;
	while (pos < content.size()) {
		size_t eol = content.find('\n', pos);
		size_t end = eol == std::string::npos ? content.size() : eol + 1;
		size_t skip = 0;
		// "YYYY-MM-DDTHH:MM:SSZ " with 0 to 9 fraction digits, then one space, at line start only.
		size_t line_len = end - pos;
		if (line_len > 20 && content[pos + 4] == '-' && content[pos + 10] == 'T' && content[pos + 13] == ':') {
			size_t i = 19;
			if (content[pos + i] == '.') {
				size_t digits = 0;
				i++;
				while (i < line_len && digits < 9 && content[pos + i] >= '0' && content[pos + i] <= '9') {
					i++;
					digits++;
				}
				if (digits == 0) {
					i = 0;
				}
			}
			if (i > 0 && i + 1 < line_len && content[pos + i] == 'Z' && content[pos + i + 1] == ' ') {
				skip = i + 2;
			}
		}
		// A "##[error]" or "##[warning]" annotation marker sits before the text it marks.
		for (const char *marker : {"##[error]", "##[warning]"}) {
			size_t len = std::char_traits<char>::length(marker);
			if (content.compare(pos + skip, len, marker) == 0) {
				skip += len;
				break;
			}
		}
		out.append(content, pos + skip, end - pos - skip);
		pos = end;
	}
	return out;
}

// Split a comma-separated format string into individual format names.
// Trims whitespace from each entry. Returns empty vector if no commas found.
// Intentionally lenient: empty tokens from double commas or trailing commas
// are silently dropped (e.g., "gcc_text,,make_error" → ["gcc_text", "make_error"]).
static std::vector<std::string> SplitFormatList(const std::string &format_name) {
	if (format_name.find(',') == std::string::npos) {
		return {};
	}
	std::vector<std::string> formats;
	std::istringstream stream(format_name);
	std::string token;
	while (std::getline(stream, token, ',')) {
		// Trim whitespace
		size_t start = token.find_first_not_of(" \t");
		size_t end = token.find_last_not_of(" \t");
		if (start != std::string::npos) {
			formats.push_back(token.substr(start, end - start + 1));
		}
	}
	return formats;
}

// Simple Levenshtein edit distance for fuzzy format name matching.
static size_t EditDistance(const std::string &a, const std::string &b) {
	size_t m = a.size(), n = b.size();
	std::vector<std::vector<size_t>> dp(m + 1, std::vector<size_t>(n + 1));
	for (size_t i = 0; i <= m; i++) {
		dp[i][0] = i;
	}
	for (size_t j = 0; j <= n; j++) {
		dp[0][j] = j;
	}
	for (size_t i = 1; i <= m; i++) {
		for (size_t j = 1; j <= n; j++) {
			size_t cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
			dp[i][j] = std::min({dp[i - 1][j] + 1, dp[i][j - 1] + 1, dp[i - 1][j - 1] + cost});
		}
	}
	return dp[m][n];
}

// Length of shared prefix between two strings.
static size_t SharedPrefix(const std::string &a, const std::string &b) {
	size_t len = std::min(a.size(), b.size());
	for (size_t i = 0; i < len; i++) {
		if (a[i] != b[i]) {
			return i;
		}
	}
	return len;
}

// Find the closest registered format name to the given invalid name.
// Uses edit distance with shared-prefix tiebreaker so "gcc_error" suggests
// "gcc_text" (same prefix) rather than "error" (shorter distance).
static std::string SuggestFormat(const std::string &invalid_name) {
	auto &registry = ParserRegistry::getInstance();
	auto all_names = registry.getAllFormatNames();

	std::string best_match;
	size_t best_distance = std::string::npos;
	size_t best_prefix = 0;

	for (const auto &name : all_names) {
		size_t dist = EditDistance(invalid_name, name);
		size_t prefix = SharedPrefix(invalid_name, name);
		// Score combines edit distance with prefix bonus.
		// Subtract prefix length from distance so "gcc_text" (dist=5, prefix=4 → score=1)
		// beats "error" (dist=4, prefix=0 → score=4) for input "gcc_error".
		size_t score = dist > prefix ? dist - prefix : 0;
		size_t best_score = best_distance > best_prefix ? best_distance - best_prefix : 0;
		if (score < best_score || (score == best_score && dist < best_distance)) {
			best_distance = dist;
			best_prefix = prefix;
			best_match = name;
		}
	}

	// Only suggest if reasonably close (within half the length of the input)
	if (best_distance <= (invalid_name.size() + 1) / 2 && !best_match.empty()) {
		return best_match;
	}
	return "";
}

// Check if format string looks like a config file path.
//
// FOOTGUN (documented): any `format` argument ending in `.json`, prefixed with
// `config:`, or an http(s) URL containing `.json` is treated as a *config file
// path* and read via the file system, not as a format name. A typo such as
// format:='eslint.json' therefore silently triggers a file/URL fetch rather than
// an "unknown format" error. This only reaches sources DuckDB's own
// `enable_external_access` already permits (so it is not an access-control
// bypass), but it is surprising. Callers who mean a format name should pass a
// bare identifier (e.g. 'eslint_json'); a config file must be an intentional,
// reviewed choice. See advisory GHSA-cvx3-3g3w-m22r item 4.
static bool IsConfigFilePath(const std::string &format_name) {
	// Check for explicit config: prefix
	if (format_name.substr(0, 7) == "config:") {
		return true;
	}

	// Check for .json extension
	if (format_name.length() > 5) {
		std::string ext = format_name.substr(format_name.length() - 5);
		std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
		if (ext == ".json") {
			return true;
		}
	}

	// Check for URL patterns that might be config files
	if ((format_name.substr(0, 7) == "http://" || format_name.substr(0, 8) == "https://") &&
	    format_name.find(".json") != std::string::npos) {
		return true;
	}

	return false;
}

// Extract config file path from format string
static std::string ExtractConfigPath(const std::string &format_name) {
	if (format_name.substr(0, 7) == "config:") {
		return format_name.substr(7);
	}
	return format_name;
}

static std::vector<ValidationEvent> ParseContentSingle(ClientContext &context, const std::string &content,
                                                       const std::string &format_name);
static std::vector<ValidationEvent> ParseContentImpl(ClientContext &context, const std::string &content,
                                                     const std::string &format_name, bool add_gcc);

// add_gcc is false for an entry of a comma list: a list behaves as before #88.
static std::vector<ValidationEvent> ParseContentImpl(ClientContext &context, const std::string &content,
                                                     const std::string &format_name, bool add_gcc) {
	std::vector<ValidationEvent> events;

	if (format_name.empty() || format_name == "unknown" || format_name == "auto") {
		return events; // Invalid format, return empty
	}

	if (format_name == kBuildMergeFormat) {
		std::vector<std::vector<ValidationEvent>> per_format;
		for (auto *fmt : BUILD_MERGE_FORMATS) {
			per_format.push_back(ParseContentSingle(context, content, fmt));
		}
		return MergeBuildEvents(per_format);
	}

	if (add_gcc && AddsCompilerDiagnostics(format_name)) {
		auto wrapped = ParseContentSingle(context, content, format_name);
		auto gcc_events = ParseContentSingle(
		    context, format_name == "github_actions" ? StripActionsTimestamps(content) : content, "gcc_text");
		int64_t next_id = wrapped.empty() ? 1 : wrapped.back().event_id + 1;
		for (auto &event : gcc_events) {
			event.event_id = next_id++;
			event.tool_name = "gcc";
			wrapped.push_back(std::move(event));
		}
		return wrapped;
	}

	return ParseContentSingle(context, content, format_name);
}

std::vector<ValidationEvent> ParseContent(ClientContext &context, const std::string &content,
                                          const std::string &format_name) {
	return ParseContentImpl(context, content, format_name, true);
}

static std::vector<ValidationEvent> ParseContentSingle(ClientContext &context, const std::string &content,
                                                       const std::string &format_name) {
	std::vector<ValidationEvent> events;

	// Check for comma-separated format list (e.g., "gcc_text,make_error,cake_error")
	// Try each format in order, return events from first one that produces results.
	auto format_list = SplitFormatList(format_name);
	if (!format_list.empty()) {
		for (const auto &fmt : format_list) {
			auto fmt_events = ParseContentImpl(context, content, fmt, false);
			if (!fmt_events.empty()) {
				return fmt_events;
			}
		}
		return events; // No format in list produced events
	}

	// Check if this is an inline config file path
	if (IsConfigFilePath(format_name)) {
		std::string config_path = ExtractConfigPath(format_name);

		// Read config file content
		std::string config_content = ReadContentFromSource(context, config_path);
		if (config_content.empty()) {
			return events; // Could not read config file
		}

		// Create temporary parser from config
		try {
			auto parser = ConfigBasedParser::FromJson(config_content);
			events = parser->parse(content);
		} catch (const std::exception &) {
			// Config parsing failed, return empty
			return events;
		}

		return events;
	}

	auto &registry = ParserRegistry::getInstance();

	// Check if this is a format group (e.g., "python", "rust", "ci")
	if (registry.isGroup(format_name)) {
		// Get all parsers in this group, sorted by priority
		auto group_parsers = registry.getParsersByGroup(format_name);

		// Try each parser in priority order until one produces events
		for (auto *parser : group_parsers) {
			if (parser->canParse(content)) {
				auto effective = MaybeExtractContent(content, parser->getContentFamily());
				if (parser->requiresContext()) {
					auto parsed_events = parser->parseWithContext(context, effective);
					events.insert(events.end(), parsed_events.begin(), parsed_events.end());
				} else {
					auto parsed_events = parser->parse(effective);
					events.insert(events.end(), parsed_events.begin(), parsed_events.end());
				}
				if (!events.empty()) {
					return events; // Found a parser that produced events
				}
			}
		}
		return events; // No parser in group could parse this content
	}

	// Not a group - try direct format lookup
	auto *parser = registry.getParser(format_name);

	if (!parser) {
		return events; // No parser found
	}

	// Parser found - extract structured content if needed, then dispatch
	auto effective = MaybeExtractContent(content, parser->getContentFamily());
	if (parser->requiresContext()) {
		events = parser->parseWithContext(context, effective);
	} else {
		events = parser->parse(effective);
	}

	return events;
}

std::vector<ValidationEvent> ParseContentAuto(ClientContext &context, const std::string &content) {
	std::string format = DetectFormat(content);
	if (format.empty()) {
		return {}; // No format detected
	}
	return ParseContent(context, content, format);
}

std::string DetectFormat(const std::string &content) {
	auto &registry = ParserRegistry::getInstance();
	auto *parser = registry.findParser(content);
	if (parser) {
		return parser->getFormatName();
	}
	return ""; // No format detected
}

std::string DetectFormatForParse(const std::string &content) {
	std::string format = DetectFormat(content);
	return IsBuildMergeMember(format) ? std::string(kBuildMergeFormat) : format;
}

bool IsValidFormat(const std::string &format_name) {
	if (format_name.empty() || format_name == "unknown") {
		return false;
	}
	if (format_name == "auto") {
		return true; // "auto" is always valid
	}

	// Comma-separated format lists: each entry must be a valid concrete format.
	// "auto" and "unknown" are not allowed inside a list — "auto" would be a
	// silent no-op (ParseContent returns empty for it), and "unknown" is invalid.
	auto format_list = SplitFormatList(format_name);
	if (!format_list.empty()) {
		for (const auto &fmt : format_list) {
			if (fmt == "auto" || fmt == "unknown") {
				return false;
			}
			if (!IsValidFormat(fmt)) {
				return false;
			}
		}
		return true;
	}

	// Config file paths are valid format specifiers
	if (IsConfigFilePath(format_name)) {
		return true;
	}

	auto &registry = ParserRegistry::getInstance();
	return registry.hasFormat(format_name) || registry.isGroup(format_name);
}

std::string FormatValidationError(const std::string &format_str) {
	// Check for comma-separated list — identify which entry is invalid
	auto format_list = SplitFormatList(format_str);
	if (!format_list.empty()) {
		for (const auto &fmt : format_list) {
			if (fmt == "auto" || fmt == "unknown" || !IsValidFormat(fmt)) {
				std::string msg = "Unknown format '" + fmt + "' in format list '" + format_str + "'.";
				std::string suggestion = SuggestFormat(fmt);
				if (!suggestion.empty()) {
					msg += " Did you mean '" + suggestion + "'?";
				} else {
					msg += " Use 'auto' for auto-detection or see docs/formats.md for supported formats.";
				}
				return msg;
			}
		}
	}

	// Single format name
	std::string msg = "Unknown format: '" + format_str + "'.";
	std::string suggestion = SuggestFormat(format_str);
	if (!suggestion.empty()) {
		msg += " Did you mean '" + suggestion + "'?";
	} else {
		msg += " Use 'auto' for auto-detection or see docs/formats.md for supported formats.";
	}
	return msg;
}

std::vector<ValidationEvent> ParseContentRegexp(const std::string &content, const std::string &pattern,
                                                bool include_unparsed) {
	std::vector<ValidationEvent> events;
	RegexpParser::ParseWithRegexp(content, pattern, events, include_unparsed);
	return events;
}

static std::vector<ValidationEvent> ParseFileImpl(ClientContext &context, const std::string &file_path,
                                                  const std::string &format_name, bool add_gcc) {
	std::vector<ValidationEvent> events;

	if (format_name.empty() || format_name == "unknown" || format_name == "auto") {
		return events;
	}

	if (format_name == kBuildMergeFormat || (add_gcc && AddsCompilerDiagnostics(format_name))) {
		std::string content = ReadContentFromSource(context, file_path);
		if (content.empty()) {
			return events;
		}
		return ParseContent(context, content, format_name);
	}

	// Check for comma-separated format list.
	// Note: each failed format may re-read the file from disk. Acceptable for
	// the expected 2-3 format lists; not optimized for longer chains.
	auto format_list = SplitFormatList(format_name);
	if (!format_list.empty()) {
		for (const auto &fmt : format_list) {
			auto fmt_events = ParseFileImpl(context, file_path, fmt, false);
			if (!fmt_events.empty()) {
				return fmt_events;
			}
		}
		return events;
	}

	// Check if this is an inline config file path
	if (IsConfigFilePath(format_name)) {
		std::string config_path = ExtractConfigPath(format_name);

		// Read config file content
		std::string config_content = ReadContentFromSource(context, config_path);
		if (config_content.empty()) {
			return events; // Could not read config file
		}

		// Read log file content
		std::string log_content = ReadContentFromSource(context, file_path);
		if (log_content.empty()) {
			return events; // Could not read log file
		}

		// Create temporary parser from config and parse
		try {
			auto parser = ConfigBasedParser::FromJson(config_content);
			events = parser->parse(log_content);
		} catch (const std::exception &) {
			// Config parsing failed, return empty
			return events;
		}

		return events;
	}

	auto &registry = ParserRegistry::getInstance();
	auto *parser = registry.getParser(format_name);

	if (!parser) {
		return events;
	}

	// If parser supports file-based parsing with TEXT content, use file path directly
	if (parser->supportsFileParsing() && parser->getContentFamily() == ContentFamily::TEXT) {
		return parser->parseFile(context, file_path);
	}

	// Read content, extract structured section if needed, then dispatch
	std::string content = ReadContentFromSource(context, file_path);
	if (content.empty()) {
		return events;
	}

	auto effective = MaybeExtractContent(content, parser->getContentFamily());
	if (parser->requiresContext()) {
		events = parser->parseWithContext(context, effective);
	} else {
		events = parser->parse(effective);
	}

	return events;
}

std::vector<ValidationEvent> ParseFile(ClientContext &context, const std::string &file_path,
                                       const std::string &format_name) {
	return ParseFileImpl(context, file_path, format_name, true);
}

} // namespace duckdb
