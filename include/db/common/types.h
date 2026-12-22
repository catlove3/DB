#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace db {
	// Runtime file ID; 0 is valid and reopening can assign a different ID.
	// These integer aliases do not prevent mixing file/page/frame IDs at compile time.
	typedef std::uint64_t file_id;
	// Zero-based page number within a file, independent of its current cache frame.
	typedef std::uint64_t page_id;
	// Bytes per page in the persistent format, not the number of cache frames.
	constexpr const std::uint64_t page_size = 8192;
	// Owned page bytes; identity and dirty state are stored separately.
	typedef std::array<std::byte, page_size> page;
	// Reusable buffer-pool slot, never a persistent record address.
	typedef std::uint32_t frame_id;
	typedef std::uint32_t slot_id;
	// Persistent catalog IDs start at 1; each type's maximum means unassigned.
	// Zero remains outside the allocated catalog ID range; runtime file_id may be 0.
	typedef std::uint64_t database_id;
	typedef std::uint64_t table_id;
	typedef std::uint64_t index_id;
	typedef std::uint64_t constraint_id;
	typedef std::uint32_t column_id;
	constexpr database_id invalid_database_id = std::numeric_limits<database_id>::max();
	constexpr table_id invalid_table_id = std::numeric_limits<table_id>::max();
	constexpr index_id invalid_index_id = std::numeric_limits<index_id>::max();
	constexpr constraint_id invalid_constraint_id = std::numeric_limits<constraint_id>::max();
	constexpr column_id invalid_column_id = std::numeric_limits<column_id>::max();

	constexpr page_id invalid_page_id = std::numeric_limits<page_id>::max();
	constexpr slot_id invalid_slot_id = std::numeric_limits<slot_id>::max();
	// File header at page 0, record metadata at page 1, record data from page 2.
	constexpr page_id record_meta_page = 1;
	constexpr page_id first_record_data_page = 2;

	typedef std::vector<std::byte> record_bytes;

	struct rid
	{
		page_id pid;
		slot_id sid;
		bool operator==(const rid & r) const noexcept
		{
			return pid == r.pid && sid == r.sid;
		}
		rid():pid(invalid_page_id),sid(invalid_slot_id){}
	};

	struct scan_item
	{
		rid id;
		record_bytes bytes;
	};

	struct date_value
	{
		// Encoded as year * 10000 + month * 100 + day (0000-01-01 .. 9999-12-31).
		// Lexicographical integer order matches chronological order.
		std::int32_t encoded = 0;

		bool operator==(const date_value& other) const noexcept { return encoded == other.encoded; }
		bool operator!=(const date_value& other) const noexcept { return encoded != other.encoded; }
		bool operator<(const date_value& other) const noexcept { return encoded < other.encoded; }
		bool operator<=(const date_value& other) const noexcept { return encoded <= other.encoded; }
		bool operator>(const date_value& other) const noexcept { return encoded > other.encoded; }
		bool operator>=(const date_value& other) const noexcept { return encoded >= other.encoded; }
	};

	inline bool is_leap_year(int year) noexcept
	{
		return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
	}

	inline int days_in_month(int year, int month) noexcept
	{
		static constexpr int kDays[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
		if (month < 1 || month > 12)
			return 0;
		if (month == 2 && is_leap_year(year))
			return 29;
		return kDays[month - 1];
	}

	inline bool is_valid_date_parts(int year, int month, int day) noexcept
	{
		if (year < 0 || year > 9999 || month < 1 || month > 12)
			return false;
		return day >= 1 && day <= days_in_month(year, month);
	}

	inline bool is_valid_date(date_value d) noexcept
	{
		if (d.encoded < 101 || d.encoded > 99991231)
			return false;
		int year = d.encoded / 10000;
		int month = (d.encoded / 100) % 100;
		int day = d.encoded % 100;
		return is_valid_date_parts(year, month, day);
	}

	inline std::optional<date_value> parse_date(std::string_view text) noexcept
	{
		if (text.size() != 10 || text[4] != '-' || text[7] != '-')
			return std::nullopt;
		auto parse_digits = [](std::string_view part) -> std::optional<int>
		{
			int result = 0;
			for (char ch : part)
			{
				if (ch < '0' || ch > '9')
					return std::nullopt;
				result = result * 10 + (ch - '0');
			}
			return result;
		};
		auto year = parse_digits(text.substr(0, 4));
		auto month = parse_digits(text.substr(5, 2));
		auto day = parse_digits(text.substr(8, 2));
		if (!year || !month || !day || !is_valid_date_parts(*year, *month, *day))
			return std::nullopt;
		return date_value{*year * 10000 + *month * 100 + *day};
	}

	inline std::string format_date(date_value d)
	{
		int year = d.encoded / 10000;
		int month = (d.encoded / 100) % 100;
		int day = d.encoded % 100;
		char buf[16];
		std::snprintf(buf, sizeof(buf), "%04d-%02d-%02d", year, month, day);
		return std::string(buf);
	}

	typedef std::variant<
    std::monostate,  // SQL NULL
    std::int32_t,   // INT
    double,         // FLOAT
    std::string,    // VARCHAR
    date_value      // DATE
	> value;
	typedef std::vector<value> row;


	enum class data_type
	{
		INT,
		FLOAT,
		VARCHAR,
		DATE
	};

	// SQL predicates keep UNKNOWN separate from false; WHERE retains only true_value.
	enum class truth_value
	{
		false_value,
		true_value,
		unknown
	};

	// Shared operation progress; callers keep this object even when a service throws.
	enum class statement_phase
	{
		preparing,
		applying_row,
		between_rows,
		metadata_published
	};

	struct statement_context
	{
		statement_phase phase = statement_phase::preparing;
		std::uint64_t completed_rows = 0;
		std::optional<std::string> input_path;
		std::optional<std::size_t> input_line;
		void set_state(
			statement_phase p,
			std::uint64_t c,
			std::optional<std::string> ip,
			std::optional<std::size_t> il
		);
	};

}
