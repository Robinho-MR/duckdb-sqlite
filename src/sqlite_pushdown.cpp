#include "sqlite_pushdown.hpp"

#include "sqlite_catalog.hpp"
#include "sqlite_db.hpp"
#include "sqlite_scan.hpp"
#include "sqlite3.h"

#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <deque>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <utility>

namespace sqlite_scanner {

using duckdb::cxx::Context;

//===--------------------------------------------------------------------===//
// JSON
//===--------------------------------------------------------------------===//
namespace {

class JSONParser {
public:
	explicit JSONParser(std::string_view json) : json(json) {
	}

	JSONValue ParseDocument() {
		auto result = ParseValue(0);
		SkipWhitespace();
		if (pos != json.size()) {
			Fail();
		}
		return result;
	}

private:
	[[noreturn]] void Fail() const {
		ThrowError(ErrorCode::INTERNAL, "Malformed JSON at offset " + std::to_string(pos));
	}

	void SkipWhitespace() {
		while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\n' || json[pos] == '\r' || json[pos] == '\t')) {
			pos++;
		}
	}

	bool Consume(char c) {
		SkipWhitespace();
		if (pos < json.size() && json[pos] == c) {
			pos++;
			return true;
		}
		return false;
	}

	void Expect(char c) {
		if (!Consume(c)) {
			Fail();
		}
	}

	bool ConsumeWord(const char *word) {
		auto length = std::strlen(word);
		if (json.substr(pos, length) == word) {
			pos += length;
			return true;
		}
		return false;
	}

	static void AppendUTF8(std::string &result, uint32_t code) {
		if (code < 0x80) {
			result += static_cast<char>(code);
		} else if (code < 0x800) {
			result += static_cast<char>(0xC0 | (code >> 6));
			result += static_cast<char>(0x80 | (code & 0x3F));
		} else if (code < 0x10000) {
			result += static_cast<char>(0xE0 | (code >> 12));
			result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
			result += static_cast<char>(0x80 | (code & 0x3F));
		} else {
			result += static_cast<char>(0xF0 | (code >> 18));
			result += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
			result += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
			result += static_cast<char>(0x80 | (code & 0x3F));
		}
	}

	uint32_t ParseHex4() {
		if (pos + 4 > json.size()) {
			Fail();
		}
		uint32_t code = 0;
		for (idx_t i = 0; i < 4; i++) {
			auto c = json[pos++];
			code <<= 4;
			if (c >= '0' && c <= '9') {
				code |= static_cast<uint32_t>(c - '0');
			} else if (c >= 'a' && c <= 'f') {
				code |= static_cast<uint32_t>(c - 'a' + 10);
			} else if (c >= 'A' && c <= 'F') {
				code |= static_cast<uint32_t>(c - 'A' + 10);
			} else {
				Fail();
			}
		}
		return code;
	}

	std::string ParseString() {
		Expect('"');
		std::string result;
		while (true) {
			if (pos >= json.size()) {
				Fail();
			}
			auto c = json[pos++];
			if (c == '"') {
				return result;
			}
			if (c != '\\') {
				result += c;
				continue;
			}
			if (pos >= json.size()) {
				Fail();
			}
			c = json[pos++];
			switch (c) {
			case '"':
			case '\\':
			case '/':
				result += c;
				break;
			case 'b':
				result += '\b';
				break;
			case 'f':
				result += '\f';
				break;
			case 'n':
				result += '\n';
				break;
			case 'r':
				result += '\r';
				break;
			case 't':
				result += '\t';
				break;
			case 'u': {
				auto code = ParseHex4();
				if (code >= 0xD800 && code < 0xDC00 && json.substr(pos, 2) == "\\u") {
					pos += 2;
					auto low = ParseHex4();
					code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
				}
				AppendUTF8(result, code);
				break;
			}
			default:
				Fail();
			}
		}
	}

	JSONValue ParseValue(idx_t depth) {
		if (depth > 1000) {
			ThrowError(ErrorCode::INVALID_INPUT, "The query is nested too deeply to push it down");
		}
		SkipWhitespace();
		if (pos >= json.size()) {
			Fail();
		}
		JSONValue result;
		auto c = json[pos];
		if (c == '{') {
			pos++;
			result.kind = JSONValue::Kind::OBJECT;
			if (Consume('}')) {
				return result;
			}
			do {
				SkipWhitespace();
				auto key = ParseString();
				Expect(':');
				result.members.emplace_back(std::move(key), ParseValue(depth + 1));
			} while (Consume(','));
			Expect('}');
		} else if (c == '[') {
			pos++;
			result.kind = JSONValue::Kind::ARRAY;
			if (Consume(']')) {
				return result;
			}
			do {
				result.items.push_back(ParseValue(depth + 1));
			} while (Consume(','));
			Expect(']');
		} else if (c == '"') {
			result.kind = JSONValue::Kind::STRING;
			result.text = ParseString();
		} else if (ConsumeWord("true")) {
			result.kind = JSONValue::Kind::BOOLEAN;
			result.boolean = true;
		} else if (ConsumeWord("false")) {
			result.kind = JSONValue::Kind::BOOLEAN;
		} else if (ConsumeWord("null")) {
			result.kind = JSONValue::Kind::NUL;
		} else {
			auto start = pos;
			while (pos < json.size() &&
			       (std::isdigit(static_cast<unsigned char>(json[pos])) || json[pos] == '-' || json[pos] == '+' ||
			        json[pos] == '.' || json[pos] == 'e' || json[pos] == 'E')) {
				pos++;
			}
			if (start == pos) {
				Fail();
			}
			result.kind = JSONValue::Kind::NUMBER;
			result.text = std::string(json.substr(start, pos - start));
		}
		return result;
	}

private:
	std::string_view json;
	idx_t pos = 0;
};

const std::vector<JSONValue> &EmptyItems() {
	static const std::vector<JSONValue> empty;
	return empty;
}

} // namespace

const JSONValue *JSONValue::Get(std::string_view key) const {
	for (auto &member : members) {
		if (member.first == key) {
			return &member.second;
		}
	}
	return nullptr;
}

std::string JSONValue::GetString(std::string_view key) const {
	auto value = Get(key);
	return value && value->kind == Kind::STRING ? value->text : std::string();
}

const std::vector<JSONValue> &JSONValue::GetItems(std::string_view key) const {
	auto value = Get(key);
	return value && value->kind == Kind::ARRAY ? value->items : EmptyItems();
}

JSONValue JSONValue::Parse(std::string_view json) {
	return JSONParser(json).ParseDocument();
}

//===--------------------------------------------------------------------===//
// Writer
//===--------------------------------------------------------------------===//
namespace {

//! Thrown for a construct the writer cannot translate faithfully: the query is left to DuckDB
struct NotPushable {
	std::string reason;
};

[[noreturn]] void Decline(const std::string &reason) {
	throw NotPushable {reason};
}

//! What the writer knows of the type of an expression. Only expressions of these classes are written.
constexpr const char *MULTIPLE_ROWS_ERROR =
    "Invalid Input Error: More than one row returned by a subquery used as an expression - scalar subqueries can "
    "only return a single row.";

enum class TypeClass : uint8_t { NUL, BOOLEAN, INTEGER, REAL, TEXT };

bool IsNumeric(TypeClass type) {
	return type == TypeClass::INTEGER || type == TypeClass::REAL;
}

//! Whether values of the two classes compare the same way in SQLite as in DuckDB
bool Comparable(TypeClass a, TypeClass b) {
	if (a == TypeClass::NUL || b == TypeClass::NUL || a == b) {
		return true;
	}
	return IsNumeric(a) && IsNumeric(b);
}

//! The class of a result combining the two, e.g. of the branches of a CASE
TypeClass Combine(TypeClass a, TypeClass b, const char *construct) {
	if (a == TypeClass::NUL) {
		return b;
	}
	if (b == TypeClass::NUL || a == b) {
		return a;
	}
	if (IsNumeric(a) && IsNumeric(b)) {
		return TypeClass::REAL;
	}
	Decline(std::string(construct) + " combines values of different types");
}

struct Written {
	std::string sql;
	TypeClass type;
	//! A HUGEINT in DuckDB (a sum of integers): SQLite's 64-bit arithmetic does not compute with it
	bool wide = false;
};

//! The SQL of an expression compared by its bytes when it is a string, as DuckDB compares strings
std::string Binary(const Written &written) {
	static const std::string SUFFIX = " COLLATE BINARY)";
	if (written.type != TypeClass::TEXT ||
	    (written.sql.size() >= SUFFIX.size() &&
	     written.sql.compare(written.sql.size() - SUFFIX.size(), SUFFIX.size(), SUFFIX) == 0)) {
		return written.sql;
	}
	return "(" + written.sql + " COLLATE BINARY)";
}

struct Relation {
	//! The name the relation is referred to by: its alias, or the name of the table
	std::string binding;
	const SQLiteTableInfo *info;
	//! Whether only qualified names refer to its columns, e.g. `excluded` of an ON CONFLICT DO UPDATE
	bool qualified_only = false;
	//! The classes of the columns of a common table expression or a subquery, null for a table of the database
	const std::vector<TypeClass> *types = nullptr;
};

//! The columns of a common table expression or of a subquery in FROM, as a relation reads them
struct DerivedTable {
	std::string name;
	SQLiteTableInfo info;
	std::vector<TypeClass> types;
};

struct SelectItem {
	Written written;
	//! The alias the query gives the column, empty when it has none
	std::string alias;
	//! The name of the column in the result when it is known: its alias, or the name of the column it reads
	std::string name;
};

class PushdownWriter {
public:
	PushdownWriter(Context &context, SQLiteTransaction &transaction) : context(context), transaction(transaction) {
	}

	std::string WriteQuery(const JSONValue &node) {
		if (IsPlainScan(node)) {
			Decline("a plain scan of a table, which the table scan reads in parallel");
		}
		std::vector<TypeClass> types;
		return WriteQueryNode(node, types);
	}

	//! Whether the query only reads columns of one table, which DuckDB's table scan does with filter pushdown
	//! Whether a WHERE clause only has the filters that the table scan pushes into SQLite
	static bool IsScanFilter(const JSONValue &expr) {
		auto expression_class = expr.GetString("class");
		auto is = [](const JSONValue *child, const char *name) {
			return child && child->GetString("class") == name;
		};
		if (expression_class == "COMPARISON") {
			auto left = expr.Get("left");
			auto right = expr.Get("right");
			return (is(left, "COLUMN_REF") && is(right, "CONSTANT")) ||
			       (is(left, "CONSTANT") && is(right, "COLUMN_REF"));
		}
		auto &children = expr.GetItems("children");
		if (expression_class == "CONJUNCTION") {
			for (auto &child : children) {
				if (!IsScanFilter(child)) {
					return false;
				}
			}
			return !children.empty();
		}
		if (expression_class == "OPERATOR") {
			auto type = expr.GetString("type");
			if (type == "OPERATOR_IS_NULL" || type == "OPERATOR_IS_NOT_NULL") {
				return children.size() == 1 && is(&children[0], "COLUMN_REF");
			}
			if (type == "COMPARE_IN") {
				if (children.size() < 2 || !is(&children[0], "COLUMN_REF")) {
					return false;
				}
				for (idx_t i = 1; i < children.size(); i++) {
					if (!is(&children[i], "CONSTANT")) {
						return false;
					}
				}
				return true;
			}
		}
		return false;
	}

	static bool IsPlainScan(const JSONValue &node) {
		if (node.GetString("type") != "SELECT_NODE" || node.Get("group_expressions") || node.Get("having")) {
			return false;
		}
		auto cte_map = node.Get("cte_map");
		if (cte_map && !cte_map->GetItems("map").empty()) {
			return false;
		}
		auto where_clause = node.Get("where_clause");
		if (where_clause && where_clause->kind != JSONValue::Kind::NUL && !IsScanFilter(*where_clause)) {
			return false;
		}
		auto aggregate_handling = node.GetString("aggregate_handling");
		if (!aggregate_handling.empty() && aggregate_handling != "STANDARD_HANDLING") {
			return false;
		}
		for (auto &member : node.members) {
			// e.g. QUALIFY, SAMPLE, DISTINCT ON: the query is more than a scan
			auto &key = member.first;
			if (key != "type" && key != "modifiers" && key != "cte_map" && key != "select_list" &&
			    key != "from_table" && key != "where_clause" && key != "aggregate_handling" &&
			    member.second.kind != JSONValue::Kind::NUL) {
				return false;
			}
		}
		auto from_table = node.Get("from_table");
		if (!from_table || from_table->GetString("type") != "BASE_TABLE") {
			return false;
		}
		for (auto &modifier : node.GetItems("modifiers")) {
			if (modifier.GetString("type") != "LIMIT_MODIFIER" || modifier.Get("offset")) {
				return false;
			}
		}
		for (auto &expr : node.GetItems("select_list")) {
			auto expression_class = expr.GetString("class");
			if (expression_class != "COLUMN_REF" && expression_class != "STAR") {
				return false;
			}
		}
		return true;
	}

	//! Writes an INSERT, UPDATE or DELETE, and the columns of its RETURNING clause into `result`
	std::string WriteModification(const JSONValue &node, PushdownTranslation &result) {
		relations.clear();
		select_items.clear();
		auto type = node.GetString("type");
		if (!node.GetItems("modifiers").empty() || (node.Get("cte_map") && !node.Get("cte_map")->members.empty())) {
			Decline("a modification with common table expressions or modifiers");
		}
		if (type == "UPDATE_QUERY_NODE") {
			CheckMembers(node, {"type", "modifiers", "cte_map", "table", "from_table", "returning_list", "set_info",
			                    "prioritize_table_when_binding"});
			return WriteUpdate(node, result);
		}
		if (type == "DELETE_QUERY_NODE") {
			CheckMembers(node,
			             {"type", "modifiers", "cte_map", "condition", "table", "using_clauses", "returning_list"});
			return WriteDelete(node, result);
		}
		if (type == "INSERT_QUERY_NODE") {
			CheckMembers(node, {"type", "modifiers", "cte_map", "select_statement", "columns", "table", "schema",
			                    "catalog", "returning_list", "on_conflict_info", "table_ref", "default_values",
			                    "column_order", "qualified_name"});
			return WriteInsert(node, result);
		}
		Decline("a modification of type " + type);
	}

private:
	//===--------------------------------------------------------------------===//
	// Modifications
	//===--------------------------------------------------------------------===//
	static void CheckMembers(const JSONValue &node, std::initializer_list<const char *> known) {
		for (auto &member : node.members) {
			bool found = false;
			for (auto key : known) {
				found = found || member.first == key;
			}
			if (!found) {
				Decline("the clause " + member.first);
			}
		}
	}

	//! Whether a value of the class is stored in the column as DuckDB would store it after casting it to the column
	//! type
	static bool Assignable(const SQLiteColumnInfo &column, TypeClass value) {
		if (value == TypeClass::NUL) {
			return true;
		}
		switch (column.kind) {
		case SQLiteColumnKind::BIGINT:
			return value == TypeClass::INTEGER || value == TypeClass::BOOLEAN;
		case SQLiteColumnKind::DOUBLE:
			return IsNumeric(value);
		case SQLiteColumnKind::VARCHAR:
			// TEXT affinity stores an integer as its digits, as DuckDB's cast writes it
			return column.utf8_text_affinity && (value == TypeClass::TEXT || value == TypeClass::INTEGER);
		default:
			return false;
		}
	}

	const SQLiteColumnInfo &FindColumn(const SQLiteTableInfo &info, const std::string &name) {
		for (auto &column : info.columns) {
			if (utils::CIEquals(column.name, name)) {
				return column;
			}
		}
		Decline("the unknown or generated column " + name);
	}

	//! The table a modification writes, which must be a table of the database without nesting
	const Relation &WriteTarget(const JSONValue *table, std::string &sql) {
		if (!table || table->GetString("type") != "BASE_TABLE") {
			Decline("a modification of something else than a table");
		}
		sql = WriteTableRef(*table);
		return relations.back();
	}

	//! The SET list of an UPDATE or of an ON CONFLICT DO UPDATE, assigning columns of `info`
	std::string WriteAssignments(const JSONValue &set_info, const SQLiteTableInfo &info) {
		auto &columns = set_info.GetItems("columns");
		auto &expressions = set_info.GetItems("expressions");
		if (columns.empty() || columns.size() != expressions.size()) {
			Decline("an UPDATE without assignments");
		}
		std::string sql;
		std::vector<const SQLiteColumnInfo *> assigned;
		for (idx_t i = 0; i < columns.size(); i++) {
			if (columns[i].kind != JSONValue::Kind::STRING) {
				Decline("the assignment of a nested column");
			}
			auto &column = FindColumn(info, columns[i].text);
			for (auto previous : assigned) {
				if (previous == &column) {
					// DuckDB reports the error
					Decline("two assignments of the column " + column.name);
				}
			}
			assigned.push_back(&column);
			if (expressions[i].GetString("class") == "DEFAULT") {
				// SQLite has no SET ... = DEFAULT
				Decline("the assignment of a DEFAULT");
			}
			auto value = WriteExpression(expressions[i], Scope::WHERE);
			if (!Assignable(column, value.type)) {
				Decline("the assignment of a value to the column " + column.name + " that DuckDB would cast");
			}
			sql += (i > 0 ? ", " : "") + utils::Quote(column.name) + " = " + value.sql;
		}
		return sql;
	}

	//! Writes the RETURNING clause, which may only return columns of the modified table
	void WriteReturning(const JSONValue &node, const Relation &target, std::string &sql, PushdownTranslation &result) {
		auto &list = node.GetItems("returning_list");
		if (list.empty()) {
			return;
		}
		std::string columns;
		auto add = [&](const SQLiteColumnInfo &column, const std::string &name) {
			columns += (columns.empty() ? "" : ", ") + utils::Quote(column.name);
			result.returning_names.push_back(name);
			result.returning_types.push_back(utils::KindToTypeName(column.kind));
		};
		auto is_target = [&](const std::string &name) {
			return utils::CIEquals(name, target.binding) || utils::CIEquals(name, target.info->name);
		};
		for (auto &expr : list) {
			auto expression_class = expr.GetString("class");
			if (expression_class == "STAR") {
				CheckMembers(expr, {"class", "type", "relation_name", "columns"});
				auto columns_value = expr.Get("columns");
				auto relation_name = expr.GetString("relation_name");
				if ((columns_value && columns_value->boolean) ||
				    (!relation_name.empty() && !is_target(relation_name))) {
					Decline("RETURNING of COLUMNS(*) or of another table");
				}
				for (auto &column : target.info->columns) {
					add(column, column.name);
				}
				continue;
			}
			if (expression_class != "COLUMN_REF") {
				// the types of other expressions are DuckDB's to decide
				Decline("RETURNING of an expression");
			}
			auto &names = expr.GetItems("column_names");
			if (names.empty() || names.size() > 2 || (names.size() == 2 && !is_target(names[0].text))) {
				Decline("RETURNING of a column of another table");
			}
			auto &column = FindColumn(*target.info, names.back().text);
			auto alias = expr.GetString("alias");
			add(column, alias.empty() ? column.name : alias);
		}
		sql += " RETURNING " + columns;
	}

	std::string WriteUpdate(const JSONValue &node, PushdownTranslation &result) {
		auto set_info = node.Get("set_info");
		if (!set_info) {
			Decline("an UPDATE without assignments");
		}
		std::string target_sql;
		auto target = WriteTarget(node.Get("table"), target_sql);
		// the tables of FROM first: the assignments and the condition can refer to them
		std::string from;
		auto from_table = node.Get("from_table");
		if (from_table) {
			from = " FROM " + WriteTableRef(*from_table);
		}
		auto sql = "UPDATE " + target_sql + " SET " + WriteAssignments(*set_info, *target.info) + from;
		auto condition = set_info->Get("condition");
		if (condition) {
			sql += " WHERE " + WriteCondition(*condition, Scope::WHERE);
		}
		WriteReturning(node, target, sql, result);
		return sql;
	}

	std::string WriteDelete(const JSONValue &node, PushdownTranslation &result) {
		std::string target_sql;
		auto target = WriteTarget(node.Get("table"), target_sql);
		std::string using_sql;
		for (auto &clause : node.GetItems("using_clauses")) {
			using_sql += (using_sql.empty() ? "" : ", ") + WriteTableRef(clause);
		}
		std::string condition_sql;
		auto condition = node.Get("condition");
		if (condition) {
			condition_sql = WriteCondition(*condition, Scope::WHERE);
		}
		auto sql = "DELETE FROM " + target_sql;
		if (!using_sql.empty()) {
			// SQLite has no DELETE ... USING: a row is deleted when a row of the USING tables matches it
			sql += " WHERE EXISTS (SELECT 1 FROM " + using_sql +
			       (condition_sql.empty() ? std::string() : " WHERE " + condition_sql) + ")";
		} else if (!condition_sql.empty()) {
			sql += " WHERE " + condition_sql;
		}
		WriteReturning(node, target, sql, result);
		return sql;
	}

	//! Whether the query of an INSERT is a VALUES list
	//! Whether a member has no content: null, false, empty, or an object of such members
	static bool IsEmptyValue(const JSONValue &value) {
		switch (value.kind) {
		case JSONValue::Kind::NUL:
			return true;
		case JSONValue::Kind::BOOLEAN:
			return !value.boolean;
		case JSONValue::Kind::STRING:
			return value.text.empty();
		case JSONValue::Kind::ARRAY:
			return value.items.empty();
		case JSONValue::Kind::OBJECT:
			for (auto &member : value.members) {
				if (!IsEmptyValue(member.second)) {
					return false;
				}
			}
			return true;
		default:
			return false;
		}
	}

	static bool IsValuesList(const JSONValue &query) {
		if (query.GetString("type") != "SELECT_NODE") {
			return false;
		}
		for (auto &member : query.members) {
			if (member.first != "type" && member.first != "select_list" && member.first != "from_table" &&
			    member.first != "aggregate_handling" && !IsEmptyValue(member.second)) {
				return false;
			}
		}
		auto aggregate_handling = query.GetString("aggregate_handling");
		if (!aggregate_handling.empty() && aggregate_handling != "STANDARD_HANDLING") {
			return false;
		}
		auto from_table = query.Get("from_table");
		auto &select_list = query.GetItems("select_list");
		if (!from_table || from_table->GetString("type") != "EXPRESSION_LIST" || select_list.size() != 1 ||
		    select_list[0].GetString("class") != "STAR") {
			return false;
		}
		for (auto &member : select_list[0].members) {
			if (member.first != "class" && member.first != "type" && !IsEmptyValue(member.second)) {
				return false;
			}
		}
		return true;
	}

	//! A value of a VALUES list, written for the column it is inserted into
	Written WriteInsertValue(const JSONValue &expr, const SQLiteColumnInfo &column) {
		if (expr.GetString("class") == "CONSTANT") {
			auto literal = expr.Get("literal");
			auto kind = literal ? literal->GetString("kind") : std::string();
			auto text = literal ? literal->GetString("text") : std::string();
			int64_t value;
			if (kind == "STRING" && column.kind == SQLiteColumnKind::BIGINT) {
				// DuckDB casts the string to the integer of the column
				bool digits = !text.empty();
				for (idx_t i = 0; i < text.size(); i++) {
					digits =
					    digits && (std::isdigit(static_cast<unsigned char>(text[i])) || (i == 0 && text[i] == '-'));
				}
				if (!digits || !ParseInteger(text, value)) {
					Decline("the string " + text + " inserted into an integer column");
				}
				return {std::to_string(value), TypeClass::INTEGER};
			}
		}
		auto written = WriteExpression(expr, Scope::WHERE);
		if (!Assignable(column, written.type)) {
			Decline("a value inserted into the column " + column.name + " that DuckDB would cast");
		}
		if (written.type == TypeClass::INTEGER && column.kind == SQLiteColumnKind::VARCHAR &&
		    expr.GetString("class") == "CONSTANT") {
			return {utils::Literal(written.sql), TypeClass::TEXT};
		}
		return written;
	}

	std::string WriteInsert(const JSONValue &node, PushdownTranslation &result) {
		if (!IsOwnTable(node.GetString("catalog"), node.GetString("schema"), node.Get("qualified_name"))) {
			Decline("an INSERT into a table of another catalog or schema");
		}
		auto table_ref = node.Get("table_ref");
		if (table_ref && !table_ref->GetString("alias").empty()) {
			Decline("an INSERT into an aliased table");
		}
		auto column_order = node.GetString("column_order");
		if (!column_order.empty() && column_order != "INSERT_BY_POSITION") {
			Decline("INSERT BY NAME");
		}
		auto &info = LookupTable(node.GetString("table"));
		Relation target;
		target.binding = info.name;
		target.info = &info;
		std::vector<const SQLiteColumnInfo *> columns;
		for (auto &name : node.GetItems("columns")) {
			auto &column = FindColumn(info, name.text);
			for (auto previous : columns) {
				if (previous == &column) {
					Decline("a column inserted twice");
				}
			}
			columns.push_back(&column);
		}
		if (columns.empty()) {
			for (auto &column : info.columns) {
				columns.push_back(&column);
			}
		}
		auto default_values = node.Get("default_values");
		auto on_conflict = node.Get("on_conflict_info");
		auto action = on_conflict ? on_conflict->GetString("action_type") : std::string("THROW");
		auto sql = "INSERT INTO " + utils::Quote(info.name);
		// the rows of a VALUES list, by inserted column, to tell whether they conflict among each other
		std::vector<std::vector<Written>> rows;
		if (default_values && default_values->boolean) {
			if (!node.GetItems("columns").empty()) {
				Decline("DEFAULT VALUES with columns");
			}
			sql += " DEFAULT VALUES";
		} else {
			auto select = node.Get("select_statement");
			auto query = select ? select->Get("node") : nullptr;
			if (!query) {
				Decline("an INSERT without values");
			}
			if (IsValuesList(*query)) {
				sql += WriteValues(*query->Get("from_table"), columns, rows);
			} else {
				if (action != "THROW") {
					Decline("ON CONFLICT with a query");
				}
				std::vector<TypeClass> types;
				auto query_sql = WriteQueryNode(*query, types);
				if (types.size() != columns.size()) {
					Decline("an INSERT of another number of columns than the table has");
				}
				for (idx_t i = 0; i < columns.size(); i++) {
					if (!Assignable(*columns[i], types[i])) {
						Decline("a value inserted into the column " + columns[i]->name + " that DuckDB would cast");
					}
				}
				sql += " (" + ColumnList(columns) + ") " + query_sql;
			}
		}
		if (action != "THROW") {
			sql += WriteOnConflict(*on_conflict, action, info, columns, rows);
		}
		WriteReturning(node, target, sql, result);
		return sql;
	}

	static std::string ColumnList(const std::vector<const SQLiteColumnInfo *> &columns) {
		std::string sql;
		for (auto column : columns) {
			sql += (sql.empty() ? "" : ", ") + utils::Quote(column->name);
		}
		return sql;
	}

	//! The VALUES of an INSERT: a column that is DEFAULT in every row is left out, so that SQLite fills it in
	std::string WriteValues(const JSONValue &values_ref, std::vector<const SQLiteColumnInfo *> &columns,
	                        std::vector<std::vector<Written>> &rows) {
		auto &values = values_ref.GetItems("values");
		if (values.empty()) {
			Decline("an empty VALUES list");
		}
		std::vector<bool> all_default(columns.size(), true);
		for (auto &row : values) {
			if (row.items.size() != columns.size()) {
				// DuckDB reports the error
				Decline("a VALUES row of another number of columns");
			}
			for (idx_t i = 0; i < columns.size(); i++) {
				all_default[i] = all_default[i] && row.items[i].GetString("class") == "DEFAULT";
			}
		}
		std::vector<const SQLiteColumnInfo *> written_columns;
		for (idx_t i = 0; i < columns.size(); i++) {
			if (!all_default[i]) {
				written_columns.push_back(columns[i]);
			}
		}
		std::string sql;
		for (auto &row : values) {
			std::vector<Written> written_row;
			for (idx_t i = 0; i < columns.size(); i++) {
				if (all_default[i]) {
					continue;
				}
				if (row.items[i].GetString("class") == "DEFAULT") {
					Decline("DEFAULT in some rows of a column only");
				}
				written_row.push_back(WriteInsertValue(row.items[i], *columns[i]));
			}
			std::string row_sql;
			for (auto &value : written_row) {
				row_sql += (row_sql.empty() ? "" : ", ") + value.sql;
			}
			sql += (sql.empty() ? "" : ", ") + ("(" + row_sql + ")");
			rows.push_back(std::move(written_row));
		}
		columns = written_columns;
		if (columns.empty()) {
			if (values.size() > 1) {
				Decline("several rows of DEFAULT values only");
			}
			return " DEFAULT VALUES";
		}
		return " (" + ColumnList(columns) + ") VALUES " + sql;
	}

	std::string WriteOnConflict(const JSONValue &on_conflict, const std::string &action, const SQLiteTableInfo &info,
	                            const std::vector<const SQLiteColumnInfo *> &columns,
	                            const std::vector<std::vector<Written>> &rows) {
		if (rows.empty()) {
			Decline("ON CONFLICT without a VALUES list");
		}
		if (on_conflict.Get("condition")) {
			Decline("ON CONFLICT with a WHERE clause on its target");
		}
		std::vector<std::pair<int, const SQLiteColumnInfo *>> key;
		for (auto &column : info.columns) {
			if (column.primary_key > 0) {
				if (column.kind != SQLiteColumnKind::BIGINT) {
					// SQLite compares the strings of a key with the collation of its column
					Decline("ON CONFLICT on a primary key that is not an integer");
				}
				key.emplace_back(column.primary_key, &column);
			}
		}
		std::sort(key.begin(), key.end());
		if (key.empty()) {
			// DuckDB checks the constraints of the table
			Decline("ON CONFLICT on a table without primary key");
		}
		auto &indexed = on_conflict.GetItems("indexed_columns");
		if (!indexed.empty()) {
			if (indexed.size() != key.size()) {
				Decline("ON CONFLICT on other columns than the primary key");
			}
			for (auto &name : indexed) {
				bool found = false;
				for (auto &entry : key) {
					found = found || utils::CIEquals(entry.second->name, name.text);
				}
				if (!found) {
					Decline("ON CONFLICT on other columns than the primary key");
				}
			}
		}
		// DuckDB refuses rows that conflict among each other, SQLite would apply the action to them in turn
		std::vector<idx_t> key_positions;
		for (auto &entry : key) {
			for (idx_t i = 0; i < columns.size(); i++) {
				if (columns[i] == entry.second) {
					key_positions.push_back(i);
				}
			}
		}
		if (key_positions.size() == key.size() && rows.size() > 1) {
			std::vector<std::string> keys;
			for (auto &row : rows) {
				std::string row_key;
				for (auto position : key_positions) {
					auto &value = row[position];
					if (value.type != TypeClass::INTEGER) {
						Decline("ON CONFLICT with rows whose keys are not constants");
					}
					for (auto c : value.sql) {
						if (!std::isdigit(static_cast<unsigned char>(c)) && c != '-') {
							Decline("ON CONFLICT with rows whose keys are not constants");
						}
					}
					row_key += value.sql + "\x1f";
				}
				keys.push_back(row_key);
			}
			std::sort(keys.begin(), keys.end());
			if (std::adjacent_find(keys.begin(), keys.end()) != keys.end()) {
				Decline("ON CONFLICT with rows that conflict among each other");
			}
		} else if (key_positions.size() != key.size() && key_positions.size() > 0) {
			Decline("ON CONFLICT with a part of the primary key inserted");
		}
		std::string target = " ON CONFLICT (";
		for (idx_t i = 0; i < key.size(); i++) {
			target += (i > 0 ? ", " : "") + utils::Quote(key[i].second->name);
		}
		target += ")";
		if (action == "NOTHING") {
			return (indexed.empty() ? std::string(" ON CONFLICT") : target) + " DO NOTHING";
		}
		if (action == "REPLACE") {
			std::string sets;
			for (auto column : columns) {
				if (column->primary_key > 0) {
					continue;
				}
				sets += (sets.empty() ? "" : ", ") + utils::Quote(column->name) + " = \"excluded\"." +
				        utils::Quote(column->name);
			}
			if (sets.empty()) {
				Decline("INSERT OR REPLACE of the primary key only");
			}
			return target + " DO UPDATE SET " + sets;
		}
		if (action != "UPDATE") {
			Decline("ON CONFLICT DO " + action);
		}
		auto set_info = on_conflict.Get("set_info");
		if (!set_info) {
			Decline("ON CONFLICT DO UPDATE without assignments");
		}
		relations.clear();
		AddRelation(info.name, info);
		AddRelation("excluded", info, true);
		auto sql = target + " DO UPDATE SET " + WriteAssignments(*set_info, info);
		auto condition = set_info->Get("condition");
		if (condition) {
			sql += " WHERE " + WriteCondition(*condition, Scope::WHERE);
		}
		return sql;
	}

public:
private:
	//===--------------------------------------------------------------------===//
	// Query nodes
	//===--------------------------------------------------------------------===//
	static bool HasCTEs(const JSONValue &node) {
		auto cte_map = node.Get("cte_map");
		return cte_map && !cte_map->GetItems("map").empty();
	}

	std::string WriteQueryNode(const JSONValue &node, std::vector<TypeClass> &types) {
		auto type = node.GetString("type");
		auto cte_count = ctes.size();
		std::string with;
		if (HasCTEs(node)) {
			with = WriteCTEs(*node.Get("cte_map"));
		}
		std::string body;
		if (type == "SELECT_NODE") {
			body = WriteSelectNode(node, types);
		} else if (type == "SET_OPERATION_NODE") {
			body = WriteSetOperationNode(node, types);
		} else {
			Decline("a query of type " + type);
		}
		// the common table expressions are only visible in the query that defines them
		ctes.resize(cte_count);
		return with + body;
	}

	//! The names of the columns of a query just written, for the relation that reads it
	DerivedTable MakeDerivedTable(const std::string &name, const std::vector<TypeClass> &types,
	                              const std::vector<JSONValue> &aliases) {
		DerivedTable result;
		result.name = name;
		result.info.name = name;
		result.types = types;
		if (aliases.size() > types.size()) {
			// DuckDB reports the error
			Decline("more column aliases than columns");
		}
		for (idx_t i = 0; i < types.size(); i++) {
			SQLiteColumnInfo column;
			if (i < aliases.size()) {
				column.name = aliases[i].text;
			} else if (i < output_names.size() && !output_names[i].empty()) {
				column.name = output_names[i];
			} else {
				// DuckDB names the column after its expression: a name only DuckDB knows refers to it
				column.name = "\x1f" + std::to_string(i);
			}
			for (auto &existing : result.info.columns) {
				if (utils::CIEquals(existing.name, column.name)) {
					Decline("two columns named " + column.name);
				}
			}
			column.kind = SQLiteColumnKind::VARCHAR;
			column.utf8_text_affinity = true;
			result.info.columns.push_back(std::move(column));
		}
		return result;
	}

	std::string ColumnNames(const DerivedTable &table) {
		std::string sql;
		for (idx_t i = 0; i < table.info.columns.size(); i++) {
			sql += (i > 0 ? ", " : "") + utils::Quote(table.info.columns[i].name);
		}
		return sql;
	}

	std::string WriteCTEs(const JSONValue &cte_map) {
		std::string sql;
		bool recursive = false;
		// the tables of the query cannot have the names of its common table expressions
		auto defined_count = defined_cte_names.size();
		for (auto &entry : cte_map.GetItems("map")) {
			defined_cte_names.push_back(entry.GetString("key"));
		}
		for (auto &entry : cte_map.GetItems("map")) {
			auto name = entry.GetString("key");
			auto value = entry.Get("value");
			auto node = value ? value->Get("query_node") : nullptr;
			if (value && !node) {
				// the format of older serialization versions
				auto query = value->Get("query");
				node = query ? query->Get("node") : nullptr;
			}
			if (name.empty() || !node || !value->GetItems("key_targets").empty() ||
			    !value->GetItems("payload_aggregates").empty()) {
				Decline("a common table expression with USING KEY");
			}
			auto materialized = value->GetString("materialized");
			for (auto &existing : ctes) {
				if (utils::CIEquals(existing.name, name)) {
					Decline("two common table expressions named " + name);
				}
			}
			auto &aliases = value->GetItems("aliases");
			std::vector<TypeClass> types;
			std::string body;
			if (node->GetString("type") == "RECURSIVE_CTE_NODE") {
				recursive = true;
				body = WriteRecursiveCTE(name, *node, aliases, types);
			} else {
				body = InSubquery([&]() { return WriteQueryNode(*node, types); });
				ctes.push_back(MakeDerivedTable(name, types, aliases));
			}
			std::string hint;
			if (materialized == "CTE_MATERIALIZE_ALWAYS") {
				hint = "MATERIALIZED ";
			} else if (materialized == "CTE_MATERIALIZE_NEVER") {
				hint = "NOT MATERIALIZED ";
			}
			sql += (sql.empty() ? "" : ", ") + utils::Quote(name) + "(" + ColumnNames(ctes.back()) + ") AS " + hint +
			       "(" + body + ")";
		}
		defined_cte_names.resize(defined_count);
		return std::string(recursive ? "WITH RECURSIVE " : "WITH ") + sql + " ";
	}

	std::string WriteRecursiveCTE(const std::string &name, const JSONValue &node, const std::vector<JSONValue> &aliases,
	                              std::vector<TypeClass> &types) {
		auto left = node.Get("left");
		auto right = node.Get("right");
		if (!left || !right || !node.GetItems("key_targets").empty()) {
			Decline("a recursive common table expression without two parts");
		}
		auto union_all = node.Get("union_all");
		bool all = union_all && union_all->boolean;
		auto left_sql = InSubquery([&]() { return WriteRecursivePart(*left, types); });
		ctes.push_back(MakeDerivedTable(name, types, aliases));
		std::vector<TypeClass> right_types;
		auto right_sql = InSubquery([&]() { return WriteRecursivePart(*right, right_types); });
		if (right_types.size() != types.size()) {
			Decline("a recursive common table expression of parts with different numbers of columns");
		}
		for (idx_t i = 0; i < types.size(); i++) {
			if (types[i] != right_types[i] && right_types[i] != TypeClass::NUL) {
				// DuckDB casts the columns of the recursive part to the types of the first
				Decline("a recursive common table expression of parts with columns of different types");
			}
		}
		return left_sql + (all ? " UNION ALL " : " UNION ") + right_sql;
	}

	//! A part of a recursive common table expression: SQLite takes neither modifiers nor CTEs there
	std::string WriteRecursivePart(const JSONValue &node, std::vector<TypeClass> &types) {
		if (node.GetString("type") != "SELECT_NODE" || HasCTEs(node) || !node.GetItems("modifiers").empty()) {
			Decline("a part of a recursive common table expression that is not a plain SELECT");
		}
		return WriteSelectNode(node, types, true);
	}

	//! Writes a query nested in another one: its tables and columns are its own
	template <class F>
	auto InSubquery(F &&write) -> decltype(write()) {
		auto saved_relations = std::move(relations);
		auto saved_items = std::move(select_items);
		auto saved_in_aggregate = in_aggregate;
		outer_relations.push_back(saved_relations);
		relations.clear();
		select_items.clear();
		in_aggregate = false;
		auto restore = [&]() {
			outer_relations.pop_back();
			relations = std::move(saved_relations);
			select_items = std::move(saved_items);
			in_aggregate = saved_in_aggregate;
		};
		try {
			auto result = write();
			restore();
			return result;
		} catch (...) {
			restore();
			throw;
		}
	}

	std::string WriteSetOperationNode(const JSONValue &node, std::vector<TypeClass> &types) {
		auto setop_type = node.GetString("setop_type");
		auto all_value = node.Get("setop_all");
		bool all = all_value && all_value->boolean;
		std::string op;
		if (setop_type == "UNION") {
			op = all ? " UNION ALL " : " UNION ";
		} else if (setop_type == "EXCEPT" && !all) {
			op = " EXCEPT ";
		} else if (setop_type == "INTERSECT" && !all) {
			op = " INTERSECT ";
		} else {
			Decline("the set operation " + setop_type + (all ? " ALL" : ""));
		}
		std::string sql;
		std::vector<std::string> first_names;
		auto &children = node.GetItems("children");
		if (children.size() < 2) {
			Decline("a set operation without two inputs");
		}
		for (idx_t i = 0; i < children.size(); i++) {
			auto &child = children[i];
			if (child.GetString("type") != "SELECT_NODE" || !child.GetItems("modifiers").empty() || HasCTEs(child)) {
				Decline("a set operation of queries that are not plain SELECTs");
			}
			std::vector<TypeClass> child_types;
			auto child_sql = WriteSelectNode(child, child_types, true);
			if (i == 0) {
				first_names = output_names;
				types = child_types;
			} else {
				if (child_types.size() != types.size()) {
					Decline("a set operation of queries with different numbers of columns");
				}
				for (idx_t c = 0; c < types.size(); c++) {
					if (types[c] != child_types[c] && types[c] != TypeClass::NUL && child_types[c] != TypeClass::NUL) {
						// DuckDB casts the columns to a common type first, SQLite compares the values as they are
						Decline("a set operation of columns of different types");
					}
					if (types[c] == TypeClass::NUL) {
						types[c] = child_types[c];
					}
				}
				sql += op;
			}
			sql += child_sql;
		}
		for (auto &modifier : node.GetItems("modifiers")) {
			auto modifier_type = modifier.GetString("type");
			if (modifier_type == "ORDER_MODIFIER") {
				std::string orders;
				for (auto &order : modifier.GetItems("orders")) {
					auto expression = order.Get("expression");
					int64_t position;
					if (!expression || !IntegerConstant(*expression, position) || position < 1 ||
					    position > static_cast<int64_t>(types.size())) {
						Decline("a set operation ordered by something else than column positions");
					}
					orders += (orders.empty() ? "" : ", ") + std::to_string(position) +
					          (types[position - 1] == TypeClass::TEXT ? " COLLATE BINARY" : "") + OrderSuffix(order);
				}
				sql += " ORDER BY " + orders;
			} else if (modifier_type == "LIMIT_MODIFIER") {
				sql += WriteLimit(modifier);
			} else {
				Decline("the modifier " + modifier_type + " of a set operation");
			}
		}
		output_names = first_names;
		return sql;
	}

	std::string WriteSelectNode(const JSONValue &node, std::vector<TypeClass> &types,
	                            bool set_operation_input = false) {
		static const char *KNOWN[] = {
		    "type",         "modifiers",         "cte_map",    "select_list",        "from_table",
		    "where_clause", "group_expressions", "group_sets", "aggregate_handling", "having"};
		for (auto &member : node.members) {
			bool known = false;
			for (auto key : KNOWN) {
				known = known || member.first == key;
			}
			if (!known) {
				Decline("the clause " + member.first);
			}
		}
		if (node.GetString("aggregate_handling") != "STANDARD_HANDLING") {
			Decline("GROUP BY ALL");
		}
		relations.clear();
		select_items.clear();
		auto from_table = node.Get("from_table");
		std::string from;
		if (from_table && from_table->GetString("type") != "EMPTY") {
			from = WriteTableRef(*from_table);
		}
		bool distinct = false;
		const JSONValue *order_modifier = nullptr;
		const JSONValue *limit_modifier = nullptr;
		for (auto &modifier : node.GetItems("modifiers")) {
			auto modifier_type = modifier.GetString("type");
			if (modifier_type == "DISTINCT_MODIFIER" && modifier.GetItems("distinct_on_targets").empty()) {
				distinct = true;
			} else if (modifier_type == "ORDER_MODIFIER" && !order_modifier) {
				order_modifier = &modifier;
			} else if (modifier_type == "LIMIT_MODIFIER" && !limit_modifier) {
				limit_modifier = &modifier;
			} else {
				Decline("the modifier " + modifier_type);
			}
		}
		// the select list first: the other clauses can refer to its aliases
		for (auto &expr : node.GetItems("select_list")) {
			if (expr.GetString("class") == "STAR") {
				ExpandStar(expr);
				continue;
			}
			SelectItem item;
			item.written = WriteExpression(expr, Scope::SELECT_LIST);
			item.alias = expr.GetString("alias");
			item.name = item.alias;
			if (item.name.empty() && expr.GetString("class") == "COLUMN_REF") {
				item.name = expr.GetItems("column_names").back().text;
			}
			select_items.push_back(std::move(item));
		}
		if (select_items.empty()) {
			Decline("a query without columns");
		}
		std::string sql = distinct ? "SELECT DISTINCT " : "SELECT ";
		std::vector<std::string> names;
		for (idx_t i = 0; i < select_items.size(); i++) {
			auto &item = select_items[i];
			names.push_back(item.name);
			types.push_back(item.written.type);
			sql += i > 0 ? ", " : "";
			sql += distinct || set_operation_input ? Binary(item.written) : item.written.sql;
			sql += " AS " + utils::Quote("c" + std::to_string(i));
		}
		if (!from.empty()) {
			sql += " FROM " + from;
		}
		auto where = node.Get("where_clause");
		if (where) {
			sql += " WHERE " + WriteCondition(*where, Scope::WHERE);
		}
		auto &groups = node.GetItems("group_expressions");
		if (!groups.empty()) {
			auto &sets = node.GetItems("group_sets");
			if (sets.size() != 1 || sets[0].items.size() != groups.size()) {
				Decline("GROUPING SETS, ROLLUP or CUBE");
			}
			std::string keys;
			for (auto &group : groups) {
				auto key = WriteGroupKey(group);
				keys += (keys.empty() ? "" : ", ") + key;
			}
			sql += " GROUP BY " + keys;
		}
		auto having = node.Get("having");
		if (having) {
			sql += " HAVING " + WriteCondition(*having, Scope::HAVING);
		}
		if (order_modifier) {
			std::string orders;
			for (auto &order : order_modifier->GetItems("orders")) {
				auto expression = order.Get("expression");
				if (!expression) {
					Decline("an ORDER BY without expression");
				}
				orders += (orders.empty() ? "" : ", ") + WriteOrderKey(*expression) + OrderSuffix(order);
			}
			sql += " ORDER BY " + orders;
		}
		if (limit_modifier) {
			sql += WriteLimit(*limit_modifier);
		}
		output_names = std::move(names);
		return sql;
	}

	std::string WriteLimit(const JSONValue &modifier) {
		std::string sql;
		auto limit = modifier.Get("limit");
		auto offset = modifier.Get("offset");
		int64_t value;
		if (limit) {
			if (!IntegerConstant(*limit, value) || value < 0) {
				Decline("a LIMIT that is not a constant row count");
			}
			sql += " LIMIT " + std::to_string(value);
		} else {
			sql += " LIMIT -1";
		}
		if (offset) {
			if (!IntegerConstant(*offset, value) || value < 0) {
				Decline("an OFFSET that is not a constant row count");
			}
			sql += " OFFSET " + std::to_string(value);
		}
		auto limit_type = modifier.GetString("limit_type");
		if (!limit_type.empty() && limit_type != "ROW_COUNT") {
			Decline("a LIMIT of type " + limit_type);
		}
		return sql;
	}

	//! The direction and the place of NULLs of an ORDER BY term, spelled out: the defaults differ between the two
	std::string OrderSuffix(const JSONValue &order) {
		auto type = order.GetString("type");
		bool descending;
		if (type == "ASCENDING") {
			descending = false;
		} else if (type == "DESCENDING") {
			descending = true;
		} else if (type == "ORDER_DEFAULT") {
			auto setting = SettingText("default_order");
			if (setting.empty() || setting == "asc" || setting == "ascending") {
				descending = false;
			} else if (setting == "desc" || setting == "descending") {
				descending = true;
			} else {
				Decline("default_order " + setting);
			}
		} else {
			Decline("the order " + type);
		}
		auto null_order = order.GetString("null_order");
		bool nulls_first;
		if (null_order == "NULLS FIRST" || null_order == "NULLS_FIRST") {
			nulls_first = true;
		} else if (null_order == "NULLS LAST" || null_order == "NULLS_LAST") {
			nulls_first = false;
		} else if (null_order == "ORDER_DEFAULT") {
			auto setting = SettingText("default_null_order");
			if (setting.empty() || setting == "nulls_last" || setting == "nulls last") {
				nulls_first = false;
			} else if (setting == "nulls_first" || setting == "nulls first") {
				nulls_first = true;
			} else if (setting == "nulls_first_on_asc_last_on_desc" || setting == "sqlite") {
				nulls_first = !descending;
			} else if (setting == "nulls_last_on_asc_first_on_desc" || setting == "postgres") {
				nulls_first = descending;
			} else {
				Decline("default_null_order " + setting);
			}
		} else {
			Decline("the null order " + null_order);
		}
		return std::string(descending ? " DESC" : " ASC") + (nulls_first ? " NULLS FIRST" : " NULLS LAST");
	}

	std::string SettingText(const char *name) {
		auto option = context.GetConfig().TryGetOption(name);
		if (!option || option->value.IsNull()) {
			return std::string();
		}
		return utils::Lower(option->value.ToText());
	}

	//===--------------------------------------------------------------------===//
	// Table references
	//===--------------------------------------------------------------------===//
	std::string WriteTableRef(const JSONValue &ref) {
		auto type = ref.GetString("type");
		if (type == "SUBQUERY" && !ref.Get("sample")) {
			return WriteSubqueryRef(ref);
		}
		if (ref.Get("sample") || !ref.GetItems("column_name_alias").empty()) {
			Decline("a table reference with a sample or column aliases");
		}
		if (type == "BASE_TABLE") {
			return WriteBaseTable(ref);
		}
		if (type == "JOIN") {
			auto left = ref.Get("left");
			auto right = ref.Get("right");
			if (!left || !right || !ref.GetItems("using_columns").empty()) {
				Decline("a join with USING");
			}
			auto join_type = ref.GetString("join_type");
			auto ref_type = ref.GetString("ref_type");
			auto left_sql = WriteTableRef(*left);
			auto right_sql = WriteTableRef(*right);
			if (ref_type == "CROSS") {
				return left_sql + " CROSS JOIN " + right_sql;
			}
			if (ref_type != "REGULAR") {
				Decline("a join of type " + ref_type);
			}
			const char *keyword;
			if (join_type == "INNER") {
				keyword = " JOIN ";
			} else if (join_type == "LEFT") {
				keyword = " LEFT JOIN ";
			} else if (join_type == "RIGHT") {
				keyword = " RIGHT JOIN ";
			} else if (join_type == "FULL") {
				keyword = " FULL JOIN ";
			} else {
				Decline("a join of type " + join_type);
			}
			auto condition = ref.Get("condition");
			if (!condition) {
				Decline("a join without condition");
			}
			return "(" + left_sql + keyword + right_sql + " ON " + WriteCondition(*condition, Scope::WHERE) + ")";
		}
		Decline("a table reference of type " + type);
	}

	std::string WriteSubqueryRef(const JSONValue &ref) {
		auto lateral = ref.GetString("lateral");
		auto subquery = ref.Get("subquery");
		auto node = subquery ? subquery->Get("node") : nullptr;
		if (!node || (!lateral.empty() && lateral != "NOT_LATERAL" && lateral != "IMPLICIT")) {
			// an implicitly lateral subquery that refers to the other tables is declined as correlated
			Decline("a LATERAL subquery");
		}
		std::vector<TypeClass> types;
		auto sql = InSubquery([&]() { return WriteQueryNode(*node, types); });
		auto alias = ref.GetString("alias");
		if (alias.empty()) {
			alias = "unnamed_subquery" + (subquery_count == 0 ? std::string() : std::to_string(subquery_count));
			subquery_count++;
		}
		derived.push_back(MakeDerivedTable(alias, types, ref.GetItems("column_name_alias")));
		auto &table = derived.back();
		AddRelation(alias, table.info, false, &table.types);
		// the query names its columns c0, c1, ...: the relation names them as DuckDB does
		std::string columns;
		for (idx_t i = 0; i < table.info.columns.size(); i++) {
			columns += (i > 0 ? ", " : "") + utils::Quote("c" + std::to_string(i)) + " AS " +
			           utils::Quote(table.info.columns[i].name);
		}
		return "(SELECT " + columns + " FROM (" + sql + ")) AS " + utils::Quote(alias);
	}

	//! Whether a table name qualified by the catalog and schema refers to a table of this database
	bool IsOwnTable(const std::string &catalog, const std::string &schema, const JSONValue *qualified) {
		auto &database = transaction.GetDatabase().GetName();
		bool own_catalog = catalog.empty() || utils::CIEquals(catalog, database);
		bool own_schema =
		    schema.empty() || utils::CIEquals(schema, "main") || (catalog.empty() && utils::CIEquals(schema, database));
		if (!own_catalog || !own_schema) {
			return false;
		}
		if (qualified) {
			auto &path = qualified->GetItems("path");
			if (path.size() > 3 || (path.size() == 3 && (catalog.empty() || schema.empty()))) {
				return false;
			}
		}
		return true;
	}

	std::string WriteBaseTable(const JSONValue &ref) {
		auto schema = ref.GetString("schema_name");
		if (!IsOwnTable(ref.GetString("catalog_name"), schema, ref.Get("qualified_name"))) {
			Decline("a table of another catalog or schema");
		}
		auto table_name = ref.GetString("table_name");
		auto alias = ref.GetString("alias");
		if (schema.empty() && ref.GetString("catalog_name").empty()) {
			for (auto it = ctes.rbegin(); it != ctes.rend(); ++it) {
				if (utils::CIEquals(it->name, table_name)) {
					AddRelation(alias.empty() ? it->name : alias, it->info, false, &it->types);
					return utils::Quote(it->name) + (alias.empty() ? std::string() : " AS " + utils::Quote(alias));
				}
			}
		}
		for (auto &cte : ctes) {
			if (utils::CIEquals(cte.name, table_name)) {
				// SQLite would read the common table expression
				Decline("a table with the name of a common table expression");
			}
		}
		for (auto &name : defined_cte_names) {
			if (utils::CIEquals(name, table_name)) {
				Decline("a table with the name of a common table expression");
			}
		}
		auto &info = LookupTable(table_name);
		AddRelation(alias.empty() ? info.name : alias, info);
		auto sql = utils::Quote(info.name);
		if (!alias.empty()) {
			sql += " AS " + utils::Quote(alias);
		}
		return sql;
	}

	const SQLiteTableInfo &LookupTable(const std::string &table_name) {
		auto entry = transaction.GetEntry(context, table_name, "table");
		auto table = dynamic_cast<SQLiteTable *>(entry);
		if (!table) {
			Decline("the view or unknown table " + table_name);
		}
		return table->GetInfo();
	}

	void AddRelation(const std::string &binding, const SQLiteTableInfo &info, bool qualified_only = false,
	                 const std::vector<TypeClass> *types = nullptr) {
		for (auto &existing : relations) {
			if (utils::CIEquals(existing.binding, binding)) {
				Decline("two tables named " + binding);
			}
		}
		Relation relation;
		relation.binding = binding;
		relation.info = &info;
		relation.qualified_only = qualified_only;
		relation.types = types;
		relations.push_back(relation);
	}

	void ExpandStar(const JSONValue &star) {
		for (auto &member : star.members) {
			if (member.first != "class" && member.first != "type" && member.first != "relation_name" &&
			    member.first != "columns") {
				Decline("a * with " + member.first);
			}
		}
		auto columns = star.Get("columns");
		if (columns && columns->boolean) {
			Decline("COLUMNS(*)");
		}
		auto relation_name = star.GetString("relation_name");
		bool found = false;
		for (auto &relation : relations) {
			if (relation_name.empty() ? relation.qualified_only : !utils::CIEquals(relation.binding, relation_name)) {
				continue;
			}
			found = true;
			for (auto &column : relation.info->columns) {
				SelectItem item;
				item.written = WriteColumn(relation, column);
				item.alias = column.name;
				item.name = column.name;
				select_items.push_back(std::move(item));
			}
		}
		if (!found) {
			Decline("a * of an unknown table");
		}
	}

	//===--------------------------------------------------------------------===//
	// Expressions
	//===--------------------------------------------------------------------===//
	//! Where an expression is: decides how a name that is not a column is resolved
	enum class Scope : uint8_t { SELECT_LIST, WHERE, HAVING, ORDER };

	static bool IntegerConstant(const JSONValue &expr, int64_t &result) {
		if (expr.GetString("class") != "CONSTANT") {
			return false;
		}
		auto literal = expr.Get("literal");
		if (!literal || literal->GetString("kind") != "INTEGER") {
			return false;
		}
		return ParseInteger(literal->GetString("text"), result);
	}

	static bool ParseInteger(const std::string &text, int64_t &result) {
		std::string digits;
		for (auto c : text) {
			if (c != '_') {
				digits += c;
			}
		}
		if (digits.empty() || digits.size() > 20) {
			return false;
		}
		errno = 0;
		char *end = nullptr;
		auto value = std::strtoll(digits.c_str(), &end, 10);
		if (errno != 0 || *end != '\0') {
			return false;
		}
		result = value;
		return true;
	}

	Written WriteColumn(const Relation &relation, const SQLiteColumnInfo &column) {
		auto sql = utils::Quote(relation.binding) + "." + utils::Quote(column.name);
		if (relation.types) {
			auto type = (*relation.types)[static_cast<idx_t>(&column - relation.info->columns.data())];
			if (type == TypeClass::TEXT) {
				return {"(" + sql + " COLLATE BINARY)", type};
			}
			if (type == TypeClass::NUL) {
				// DuckDB reads a column of NULLs as INTEGER
				Decline("a derived column of NULLs");
			}
			return {sql, type};
		}
		switch (column.kind) {
		case SQLiteColumnKind::BIGINT:
			return {sql, TypeClass::INTEGER};
		case SQLiteColumnKind::DOUBLE:
			return {sql, TypeClass::REAL};
		case SQLiteColumnKind::VARCHAR:
			if (!column.utf8_text_affinity) {
				// numbers stored in other affinities compare as numbers, other encodings order by UTF-16
				Decline("the column " + column.name + " without TEXT affinity in a UTF-8 database");
			}
			// DuckDB compares strings byte by byte, whatever collation the column has in SQLite
			return {"(" + sql + " COLLATE BINARY)", TypeClass::TEXT};
		default:
			// dates, timestamps and blobs are stored in several formats
			Decline("the column " + column.name + " of a type stored in several formats");
		}
	}

	Written WriteColumnRef(const JSONValue &expr, Scope scope) {
		auto &names = expr.GetItems("column_names");
		if (names.size() == 2) {
			for (auto &relation : relations) {
				if (!utils::CIEquals(relation.binding, names[0].text)) {
					continue;
				}
				for (auto &column : relation.info->columns) {
					if (utils::CIEquals(column.name, names[1].text)) {
						return WriteColumn(relation, column);
					}
				}
			}
			CheckNotCorrelated(names[1].text, &names[0].text);
			Decline("the column " + names[0].text + "." + names[1].text);
		}
		if (names.size() != 1) {
			Decline("a qualified column reference");
		}
		auto &name = names[0].text;
		if (scope == Scope::ORDER) {
			// ORDER BY refers to the columns of the result first
			auto alias = FindAlias(name);
			if (alias) {
				return *alias;
			}
		}
		const Relation *found_relation = nullptr;
		const SQLiteColumnInfo *found_column = nullptr;
		for (auto &relation : relations) {
			if (relation.qualified_only) {
				continue;
			}
			for (auto &column : relation.info->columns) {
				if (utils::CIEquals(column.name, name)) {
					if (found_column) {
						Decline("the ambiguous column " + name);
					}
					found_relation = &relation;
					found_column = &column;
				}
			}
		}
		if (found_column) {
			return WriteColumn(*found_relation, *found_column);
		}
		if (scope != Scope::SELECT_LIST) {
			auto alias = FindAlias(name);
			if (alias) {
				return *alias;
			}
		}
		CheckNotCorrelated(name, nullptr);
		Decline("the column " + name);
	}

	//! Declines a reference to a column of an enclosing query: SQLite evaluates a correlated subquery for every row
	void CheckNotCorrelated(const std::string &name, const std::string *binding) {
		for (auto &scope : outer_relations) {
			for (auto &relation : scope) {
				if (binding ? !utils::CIEquals(relation.binding, *binding) : relation.qualified_only) {
					continue;
				}
				for (auto &column : relation.info->columns) {
					if (utils::CIEquals(column.name, name)) {
						Decline("a correlated subquery");
					}
				}
			}
		}
	}

	//! A column of the result the query names `name`: written as the expression it stands for
	std::optional<Written> FindAlias(const std::string &name) {
		std::optional<Written> result;
		for (auto &item : select_items) {
			if (utils::CIEquals(item.alias, name)) {
				if (result) {
					Decline("the ambiguous alias " + name);
				}
				result = item.written;
			}
		}
		if (result) {
			result->sql = "(" + result->sql + ")";
		}
		return result;
	}

	std::string WriteGroupKey(const JSONValue &expr) {
		int64_t position;
		if (IntegerConstant(expr, position)) {
			if (position < 1 || position > static_cast<int64_t>(select_items.size())) {
				Decline("a GROUP BY position out of range");
			}
			return std::to_string(position);
		}
		return Binary(WriteExpression(expr, Scope::WHERE));
	}

	std::string WriteOrderKey(const JSONValue &expr) {
		int64_t position;
		if (IntegerConstant(expr, position)) {
			if (position < 1 || position > static_cast<int64_t>(select_items.size())) {
				Decline("an ORDER BY position out of range");
			}
			if (select_items[position - 1].written.wide) {
				Decline("an ORDER BY a HUGEINT");
			}
			auto type = select_items[position - 1].written.type;
			return std::to_string(position) + (type == TypeClass::TEXT ? " COLLATE BINARY" : "");
		}
		auto written = WriteExpression(expr, Scope::ORDER);
		if (written.wide) {
			Decline("an ORDER BY a HUGEINT");
		}
		return Binary(written);
	}

	std::string WriteCondition(const JSONValue &expr, Scope scope) {
		auto written = WriteExpression(expr, scope);
		if (written.type != TypeClass::BOOLEAN && written.type != TypeClass::NUL) {
			Decline("a condition that is not a boolean");
		}
		return written.sql;
	}

	Written WriteConstant(const JSONValue &expr) {
		auto literal = expr.Get("literal");
		if (!literal) {
			Decline("a constant without literal");
		}
		auto kind = literal->GetString("kind");
		auto text = literal->GetString("text");
		if (kind == "NULL_LITERAL") {
			return {"NULL", TypeClass::NUL};
		}
		if (kind == "BOOLEAN") {
			return {text == "true" ? "1" : "0", TypeClass::BOOLEAN};
		}
		if (kind == "INTEGER") {
			int64_t value;
			if (!ParseInteger(text, value) || value > std::numeric_limits<int32_t>::max() ||
			    value < std::numeric_limits<int32_t>::min()) {
				// DuckDB reads wider integers as BIGINT, HUGEINT or DECIMAL
				Decline("the integer constant " + text);
			}
			return {std::to_string(value), TypeClass::INTEGER};
		}
		if (kind == "NUMERIC") {
			for (auto c : text) {
				if (!std::isdigit(static_cast<unsigned char>(c)) && c != '.' && c != '-') {
					Decline("the number " + text);
				}
			}
			if (text.size() > 15) {
				// a DECIMAL of more digits than a double holds exactly
				Decline("the number " + text);
			}
			return {text, TypeClass::REAL};
		}
		if (kind == "STRING") {
			if (text.find('\0') != std::string::npos) {
				// SQLite reads a statement up to its first NUL byte
				Decline("a string with a NUL byte");
			}
			return {utils::Literal(text), TypeClass::TEXT};
		}
		Decline("a constant of kind " + kind);
	}

	Written WriteComparison(const char *op, const JSONValue &left_expr, const JSONValue &right_expr, Scope scope) {
		auto left = WriteExpression(left_expr, scope);
		auto right = WriteExpression(right_expr, scope);
		if (left.wide || right.wide) {
			// a sum outside of the BIGINT range is text in SQLite
			Decline("a comparison of a HUGEINT");
		}
		if (!Comparable(left.type, right.type)) {
			Decline("a comparison of values of different types");
		}
		if (left.type == TypeClass::NUL && right.type == TypeClass::NUL) {
			Decline("a comparison of NULLs");
		}
		if (left.type != TypeClass::TEXT && right.type == TypeClass::TEXT) {
			// SQLite takes the collation of the left operand first
			left.type = TypeClass::TEXT;
		}
		return {"(" + Binary(left) + " " + op + " " + right.sql + ")", TypeClass::BOOLEAN};
	}

	std::vector<const JSONValue *> Children(const JSONValue &expr) {
		std::vector<const JSONValue *> result;
		for (auto &child : expr.GetItems("children")) {
			result.push_back(&child);
		}
		return result;
	}

	Written WriteExpression(const JSONValue &expr, Scope scope) {
		auto expression_class = expr.GetString("class");
		auto type = expr.GetString("type");
		if (expression_class == "COLUMN_REF") {
			return WriteColumnRef(expr, scope);
		}
		if (expression_class == "CONSTANT") {
			return WriteConstant(expr);
		}
		if (expression_class == "COMPARISON") {
			static const std::map<std::string, const char *> OPERATORS = {
			    {"COMPARE_EQUAL", "="},
			    {"COMPARE_NOTEQUAL", "<>"},
			    {"COMPARE_LESSTHAN", "<"},
			    {"COMPARE_GREATERTHAN", ">"},
			    {"COMPARE_LESSTHANOREQUALTO", "<="},
			    {"COMPARE_GREATERTHANOREQUALTO", ">="},
			    {"COMPARE_DISTINCT_FROM", "IS DISTINCT FROM"},
			    {"COMPARE_NOT_DISTINCT_FROM", "IS NOT DISTINCT FROM"}};
			auto op = OPERATORS.find(type);
			auto left = expr.Get("left");
			auto right = expr.Get("right");
			if (op == OPERATORS.end() || !left || !right) {
				Decline("the comparison " + type);
			}
			return WriteComparison(op->second, *left, *right, scope);
		}
		if (expression_class == "CONJUNCTION") {
			const char *op = type == "CONJUNCTION_AND" ? " AND " : type == "CONJUNCTION_OR" ? " OR " : nullptr;
			auto children = Children(expr);
			if (!op || children.empty()) {
				Decline("the conjunction " + type);
			}
			std::string sql;
			for (auto child : children) {
				sql += (sql.empty() ? "" : op) + WriteCondition(*child, scope);
			}
			return {"(" + sql + ")", TypeClass::BOOLEAN};
		}
		if (expression_class == "BETWEEN") {
			auto input = expr.Get("input");
			auto lower = expr.Get("lower");
			auto upper = expr.Get("upper");
			if (!input || !lower || !upper) {
				Decline("a BETWEEN without bounds");
			}
			auto low = WriteComparison(">=", *input, *lower, scope);
			auto high = WriteComparison("<=", *input, *upper, scope);
			return {"(" + low.sql + " AND " + high.sql + ")", TypeClass::BOOLEAN};
		}
		if (expression_class == "OPERATOR") {
			return WriteOperator(expr, type, scope);
		}
		if (expression_class == "CASE") {
			return WriteCase(expr, scope);
		}
		if (expression_class == "FUNCTION") {
			return WriteFunction(expr, scope);
		}
		if (expression_class == "SUBQUERY") {
			return WriteSubquery(expr, scope);
		}
		if (expression_class == "CAST") {
			return WriteCast(expr, scope);
		}
		if (expression_class == "WINDOW") {
			return WriteWindow(expr, type, scope);
		}
		Decline("an expression of class " + expression_class);
	}

	Written WriteSubquery(const JSONValue &expr, Scope scope) {
		auto subquery_type = expr.GetString("subquery_type");
		auto subquery = expr.Get("subquery");
		auto node = subquery ? subquery->Get("node") : nullptr;
		if (!node) {
			Decline("a subquery without query");
		}
		std::vector<TypeClass> types;
		auto sql = InSubquery([&]() { return WriteQueryNode(*node, types); });
		if (subquery_type == "EXISTS" || subquery_type == "NOT_EXISTS") {
			return {std::string(subquery_type == "EXISTS" ? "(EXISTS (" : "(NOT EXISTS (") + sql + "))",
			        TypeClass::BOOLEAN};
		}
		if (types.size() != 1) {
			Decline("a subquery of more than one column");
		}
		if (subquery_type == "SCALAR") {
			if (SettingText("scalar_subquery_error_on_multiple_rows") == "false") {
				return {"(" + sql + ")", types[0]};
			}
			if (types[0] == TypeClass::NUL) {
				Decline("a scalar subquery of NULLs");
			}
			// SQLite returns the first row of a scalar subquery, DuckDB raises an error for more than one row
			return {"(SELECT CASE WHEN count(*) > 1 THEN duckdb_error('" + std::string(MULTIPLE_ROWS_ERROR) +
			            "') ELSE max(\"c0\") END FROM (SELECT * FROM (" + sql + ") LIMIT 2))",
			        types[0]};
		}
		auto child = expr.Get("child");
		if (subquery_type != "ANY" || expr.GetString("comparison_type") != "COMPARE_EQUAL" || !child) {
			Decline("a quantified comparison other than = ANY");
		}
		auto input = WriteExpression(*child, scope);
		if (!Comparable(input.type, types[0]) || (input.type == TypeClass::TEXT) != (types[0] == TypeClass::TEXT)) {
			Decline("IN with a subquery of a different type");
		}
		return {"(" + Binary(input) + " IN (" + sql + "))", TypeClass::BOOLEAN};
	}

	//! A frame boundary of a window: the offsets are integer constants
	std::string WindowBoundary(const std::string &boundary, const JSONValue *offset, bool start) {
		if (boundary == "UNBOUNDED_PRECEDING") {
			return "UNBOUNDED PRECEDING";
		}
		if (boundary == "UNBOUNDED_FOLLOWING") {
			return "UNBOUNDED FOLLOWING";
		}
		if (boundary == "CURRENT_ROW_RANGE" || boundary == "CURRENT_ROW_ROWS" || boundary == "CURRENT_ROW_GROUPS") {
			return "CURRENT ROW";
		}
		bool preceding = boundary == "EXPR_PRECEDING_ROWS" || boundary == "EXPR_PRECEDING_GROUPS";
		bool following = boundary == "EXPR_FOLLOWING_ROWS" || boundary == "EXPR_FOLLOWING_GROUPS";
		int64_t value;
		if ((!preceding && !following) || !offset || !IntegerConstant(*offset, value) || value < 0) {
			// a RANGE offset depends on the type of the ORDER BY key
			Decline("the window frame boundary " + boundary + (start ? " (start)" : " (end)"));
		}
		return std::to_string(value) + (preceding ? " PRECEDING" : " FOLLOWING");
	}

	static const char *FrameUnit(const std::string &boundary) {
		if (boundary.find("_ROWS") != std::string::npos) {
			return "ROWS";
		}
		if (boundary.find("_GROUPS") != std::string::npos) {
			return "GROUPS";
		}
		if (boundary.find("_RANGE") != std::string::npos) {
			return "RANGE";
		}
		return nullptr;
	}

	//! Writes the window functions that SQLite computes the same way: ranks, counts, min / max and lag / lead
	Written WriteWindow(const JSONValue &expr, const std::string &type, Scope scope) {
		if (scope != Scope::SELECT_LIST && scope != Scope::ORDER) {
			Decline("a window function outside of the select list and ORDER BY");
		}
		if (in_window || in_aggregate) {
			Decline("a window function in a window function or an aggregate");
		}
		auto flag = [&](const char *name) {
			auto value = expr.Get(name);
			return value && value->boolean;
		};
		if (flag("distinct") || flag("ignore_nulls") || expr.Get("filter_expr") ||
		    !expr.GetItems("arg_orders").empty()) {
			Decline("a window function with DISTINCT, IGNORE NULLS, FILTER or an argument ORDER BY");
		}
		auto qualified = expr.Get("qualified_name");
		if (qualified && qualified->GetItems("path").size() > 1) {
			Decline("a qualified window function");
		}
		auto name = utils::Lower(expr.GetString("function_name"));
		in_window = true;
		struct Reset {
			bool &flag;
			~Reset() {
				flag = false;
			}
		} reset {in_window};
		auto arguments = Arguments(expr);
		std::vector<Written> args;
		bool shift = type == "WINDOW_LAG" || type == "WINDOW_LEAD";
		for (idx_t i = 0; i < arguments.size(); i++) {
			// the offset of lag / lead is written below
			if (!shift || i != 1) {
				args.push_back(WriteExpression(*arguments[i], Scope::SELECT_LIST));
			}
		}
		if (!expr.GetItems("children").empty()) {
			Decline("a window function with children");
		}
		Written result;
		if ((type == "WINDOW_ROW_NUMBER" || type == "WINDOW_RANK" || type == "WINDOW_RANK_DENSE") && args.empty()) {
			result = {type == "WINDOW_ROW_NUMBER" ? "row_number()"
			          : type == "WINDOW_RANK"     ? "rank()"
			                                      : "dense_rank()",
			          TypeClass::INTEGER};
		} else if (type == "WINDOW_AGGREGATE" && (name == "count_star" || name == "count") && args.empty()) {
			result = {"count(*)", TypeClass::INTEGER};
		} else if (type == "WINDOW_AGGREGATE" && name == "count" && args.size() == 1) {
			result = {"count(" + args[0].sql + ")", TypeClass::INTEGER};
		} else if (type == "WINDOW_AGGREGATE" && (name == "min" || name == "max") && args.size() == 1 &&
		           args[0].type != TypeClass::NUL && args[0].type != TypeClass::BOOLEAN) {
			result = {name + "(" + Binary(args[0]) + ")", args[0].type};
		} else if (shift && !args.empty() && args.size() <= 2 && args[0].type != TypeClass::NUL &&
		           !expr.Get("offset_expr") && !expr.Get("default_expr")) {
			std::string sql = (type == "WINDOW_LAG" ? "lag(" : "lead(") + args[0].sql;
			int64_t value = 1;
			if (arguments.size() > 1 && (!IntegerConstant(*arguments[1], value) || value < 0)) {
				Decline("a lag / lead offset that is not a constant");
			}
			sql += ", " + std::to_string(value);
			if (args.size() > 1) {
				if (args[1].type != TypeClass::NUL && args[1].type != args[0].type) {
					Decline("a lag / lead default of another type");
				}
				sql += ", " + args[1].sql;
			}
			result = {sql + ")", args[0].type};
		} else {
			Decline("the window function " + name);
		}
		std::string over;
		for (auto &partition : expr.GetItems("partitions")) {
			over += (over.empty() ? "PARTITION BY " : ", ") + Binary(WriteExpression(partition, Scope::SELECT_LIST));
		}
		std::string orders;
		for (auto &order : expr.GetItems("orders")) {
			auto expression = order.Get("expression");
			if (!expression) {
				Decline("a window ORDER BY without expression");
			}
			orders += (orders.empty() ? "ORDER BY " : ", ") + Binary(WriteExpression(*expression, Scope::SELECT_LIST)) +
			          OrderSuffix(order);
		}
		if (!orders.empty()) {
			over += (over.empty() ? "" : " ") + orders;
		}
		auto start = expr.GetString("start");
		auto end = expr.GetString("end");
		auto exclude = expr.GetString("exclude_clause");
		bool default_frame = (start.empty() || start == "UNBOUNDED_PRECEDING") &&
		                     (end.empty() || end == "CURRENT_ROW_RANGE") && (exclude.empty() || exclude == "NO_OTHER");
		bool ranking = type != "WINDOW_AGGREGATE";
		if (!default_frame && !ranking) {
			auto unit = FrameUnit(end);
			if (!unit) {
				unit = FrameUnit(start);
			}
			if (!unit) {
				unit = "ROWS";
			}
			if ((FrameUnit(start) && std::string(FrameUnit(start)) != unit) ||
			    (FrameUnit(end) && std::string(FrameUnit(end)) != unit)) {
				Decline("a window frame of mixed units");
			}
			over += std::string(over.empty() ? "" : " ") + unit + " BETWEEN " +
			        WindowBoundary(start, expr.Get("start_expr"), true) + " AND " +
			        WindowBoundary(end, expr.Get("end_expr"), false);
			if (exclude == "CURRENT_ROW") {
				over += " EXCLUDE CURRENT ROW";
			} else if (exclude == "GROUP") {
				over += " EXCLUDE GROUP";
			} else if (exclude == "TIES") {
				over += " EXCLUDE TIES";
			} else if (!exclude.empty() && exclude != "NO_OTHER") {
				Decline("the window exclusion " + exclude);
			}
		} else if (!default_frame) {
			// DuckDB applies some frames to lag / lead, SQLite ignores them
			Decline("a window frame of a ranking function");
		}
		result.sql += " OVER (" + over + ")";
		return result;
	}

	//! The name of the target type of a cast, or empty for a type with modifiers or of another schema
	std::string CastTypeName(const JSONValue &expr) {
		auto type_expr = expr.Get("type_expr");
		if (!type_expr || type_expr->GetString("class") != "TYPE" || !type_expr->GetItems("children").empty() ||
		    !type_expr->GetString("catalog").empty() || !type_expr->GetString("schema").empty()) {
			return std::string();
		}
		auto qualified = type_expr->Get("qualified_name");
		if (qualified && qualified->GetItems("path").size() > 1) {
			return std::string();
		}
		auto name = type_expr->GetString("type_name");
		for (auto &c : name) {
			c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
		}
		return name;
	}

	//! Writes the casts whose result is the same in SQLite: the others are declined
	Written WriteCast(const JSONValue &expr, Scope scope) {
		auto child_expr = expr.Get("child");
		if (!child_expr) {
			Decline("a cast without child");
		}
		auto target = CastTypeName(expr);
		auto child = WriteExpression(*child_expr, scope);
		if (child.wide) {
			Decline("a cast of a HUGEINT");
		}
		if (target == "BIGINT" || target == "INT8" || target == "LONG" || target == "INT64") {
			if (child.type == TypeClass::INTEGER || child.type == TypeClass::NUL || child.type == TypeClass::BOOLEAN) {
				return {"CAST(" + child.sql + " AS INTEGER)", TypeClass::INTEGER};
			}
		} else if (target == "DOUBLE" || target == "FLOAT8") {
			if (child.type == TypeClass::INTEGER || child.type == TypeClass::REAL || child.type == TypeClass::NUL) {
				return {"CAST(" + child.sql + " AS REAL)", TypeClass::REAL};
			}
		} else if (target == "VARCHAR" || target == "TEXT" || target == "STRING") {
			if (child.type == TypeClass::INTEGER || child.type == TypeClass::TEXT || child.type == TypeClass::NUL) {
				// integers are written as their decimal digits in both
				return {"CAST(" + child.sql + " AS TEXT)", TypeClass::TEXT};
			}
		}
		Decline("a cast to " + (target.empty() ? std::string("a type with modifiers") : target));
	}

	//! The DOUBLE functions that the duckdb_* functions compute with the C library, like DuckDB
	static bool IsMathFunction(const std::string &name, idx_t count) {
		if (count == 1) {
			for (auto function :
			     {"sqrt", "cbrt", "exp", "ln", "log", "log10", "log2", "sin", "cos", "tan", "asin", "acos", "atan"}) {
				if (name == function) {
					return true;
				}
			}
			return false;
		}
		return count == 2 && (name == "pow" || name == "power" || name == "atan2");
	}

	//! Whether the division and modulo by zero raise an error and the floating point division yields infinity
	bool HasDefaultDivisionSemantics() {
		return SettingText("ieee_floating_point_ops") != "false" && SettingText("error_on_division_by_zero") != "false";
	}

	bool IsConstant(const JSONValue &expr) {
		return expr.GetString("class") == "CONSTANT";
	}

	Written WriteDivision(const std::string &name, const JSONValue &left_expr, const JSONValue &right_expr,
	                      const Written &x, const Written &y) {
		if (!IsNumeric(x.type) || !IsNumeric(y.type) || !HasDefaultDivisionSemantics()) {
			Decline("a division of values that are not numbers");
		}
		if (IsConstant(left_expr) && IsConstant(right_expr)) {
			// the division of two INTEGER constants is computed in 32 bits
			Decline("a division of constants");
		}
		int64_t divisor;
		bool constant_divisor = IntegerConstant(right_expr, divisor);
		if (name == "/") {
			auto dividend = "CAST(" + x.sql + " AS REAL)";
			if (constant_divisor && divisor != 0) {
				return {"(" + dividend + " / " + y.sql + ")", TypeClass::REAL};
			}
			// SQLite yields NULL, DuckDB yields infinity or NaN, which SQLite cannot represent
			return {"(CASE WHEN " + y.sql + " = 0 THEN duckdb_divide(" + dividend + ", " + y.sql + ") ELSE " +
			            dividend + " / " + y.sql + " END)",
			        TypeClass::REAL};
		}
		if (x.type != TypeClass::INTEGER || y.type != TypeClass::INTEGER) {
			// DuckDB computes these for floating point numbers as well
			Decline("an integer division of values that are not integers");
		}
		auto op = name == "%" ? " % " : " / ";
		// the minimum of BIGINT modulo -1 is 0 in both
		if (constant_divisor && divisor != 0 && (divisor != -1 || name == "%")) {
			return {"(" + x.sql + op + y.sql + ")", TypeClass::INTEGER};
		}
		// SQLite yields NULL for a division by zero and a REAL for the minimum of BIGINT divided by -1
		std::string sql = "(CASE WHEN " + y.sql + " = 0 THEN duckdb_error('Division by zero')";
		if (name == "//") {
			sql +=
			    " WHEN " + y.sql + " = -1 AND " + x.sql +
			    " = (-9223372036854775807 - 1) THEN duckdb_error('Overflow in division of -9223372036854775808 / -1')";
		}
		return {sql + " ELSE " + x.sql + op + y.sql + " END)", TypeClass::INTEGER};
	}

	Written WriteOperator(const JSONValue &expr, const std::string &type, Scope scope) {
		auto children = Children(expr);
		if (children.empty()) {
			Decline("the operator " + type);
		}
		if (type == "OPERATOR_NOT" && children.size() == 1) {
			return {"(NOT " + WriteCondition(*children[0], scope) + ")", TypeClass::BOOLEAN};
		}
		if ((type == "OPERATOR_IS_NULL" || type == "OPERATOR_IS_NOT_NULL") && children.size() == 1) {
			auto child = WriteExpression(*children[0], scope);
			return {"(" + child.sql + (type == "OPERATOR_IS_NULL" ? " IS NULL)" : " IS NOT NULL)"), TypeClass::BOOLEAN};
		}
		if ((type == "COMPARE_IN" || type == "COMPARE_NOT_IN") && children.size() >= 2) {
			auto input = WriteExpression(*children[0], scope);
			if (input.wide) {
				Decline("IN of a HUGEINT");
			}
			std::string list;
			for (idx_t i = 1; i < children.size(); i++) {
				auto element = WriteExpression(*children[i], scope);
				if (!Comparable(input.type, element.type)) {
					Decline("IN with values of different types");
				}
				list += (i > 1 ? ", " : "") + element.sql;
			}
			return {"(" + Binary(input) + (type == "COMPARE_IN" ? " IN (" : " NOT IN (") + list + "))",
			        TypeClass::BOOLEAN};
		}
		if (type == "OPERATOR_COALESCE" && children.size() >= 2) {
			std::string sql;
			auto result_type = TypeClass::NUL;
			for (auto child : children) {
				auto written = WriteExpression(*child, scope);
				result_type = Combine(result_type, written.type, "COALESCE");
				sql += (sql.empty() ? "" : ", ") + written.sql;
			}
			return {"coalesce(" + sql + ")", result_type};
		}
		Decline("the operator " + type);
	}

	Written WriteCase(const JSONValue &expr, Scope scope) {
		std::string sql = "(CASE";
		auto result_type = TypeClass::NUL;
		for (auto &check : expr.GetItems("case_checks")) {
			auto when = check.Get("when_expr");
			auto then = check.Get("then_expr");
			if (!when || !then) {
				Decline("a CASE without WHEN or THEN");
			}
			sql += " WHEN " + WriteCondition(*when, scope);
			auto written = WriteExpression(*then, scope);
			result_type = Combine(result_type, written.type, "CASE");
			sql += " THEN " + written.sql;
		}
		auto else_expr = expr.Get("else_expr");
		if (else_expr) {
			auto written = WriteExpression(*else_expr, scope);
			result_type = Combine(result_type, written.type, "CASE");
			sql += " ELSE " + written.sql;
		}
		return {sql + " END)", result_type};
	}

	std::vector<const JSONValue *> Arguments(const JSONValue &expr) {
		std::vector<const JSONValue *> result;
		for (auto &argument : expr.GetItems("arguments")) {
			auto expression = argument.Get("expression");
			if (!expression || argument.Get("name")) {
				Decline("a function with named arguments");
			}
			result.push_back(expression);
		}
		return result;
	}

	Written WriteFunction(const JSONValue &expr, Scope scope) {
		auto qualified = expr.Get("qualified_name");
		if (qualified && qualified->GetItems("path").size() > 1) {
			Decline("a qualified function");
		}
		auto name = utils::Lower(expr.GetString("function_name"));
		auto distinct_value = expr.Get("distinct");
		bool distinct = distinct_value && distinct_value->boolean;
		auto order_bys = expr.Get("order_bys");
		auto export_state = expr.Get("export_state");
		if ((order_bys && !order_bys->GetItems("orders").empty()) || (export_state && export_state->boolean)) {
			Decline("a function with ORDER BY or EXPORT_STATE");
		}
		auto filter = expr.Get("filter");
		auto arguments = Arguments(expr);
		bool aggregate = name == "count_star" || name == "count" || name == "sum" || name == "avg" || name == "mean" ||
		                 name == "min" || name == "max";
		if (!aggregate && (distinct || filter)) {
			Decline("DISTINCT or FILTER of a function that is not an aggregate");
		}
		if (aggregate) {
			if (scope == Scope::WHERE || in_aggregate) {
				Decline("an aggregate in a WHERE clause or in another aggregate");
			}
			in_aggregate = true;
			auto result = WriteAggregate(name, arguments, distinct, scope);
			in_aggregate = false;
			if (filter) {
				in_aggregate = true;
				auto condition = WriteCondition(*filter, Scope::WHERE);
				in_aggregate = false;
				result.sql += " FILTER (WHERE " + condition + ")";
			}
			return result;
		}
		std::vector<Written> args;
		for (auto argument : arguments) {
			args.push_back(WriteExpression(*argument, scope));
			if (args.back().wide) {
				Decline("the function " + name + " of a HUGEINT");
			}
		}
		if ((name == "+" || name == "-" || name == "*") && args.size() == 2) {
			if (args[0].type != TypeClass::INTEGER || args[1].type != TypeClass::INTEGER) {
				// integer arithmetic fails on overflow in both: other types round and overflow differently
				Decline("arithmetic on values that are not integers");
			}
			const char *function = name == "+" ? "duckdb_add(" : name == "-" ? "duckdb_subtract(" : "duckdb_multiply(";
			return {function + args[0].sql + ", " + args[1].sql + ")", TypeClass::INTEGER};
		}
		if ((name == "/" || name == "//" || name == "%") && args.size() == 2) {
			return WriteDivision(name, *arguments[0], *arguments[1], args[0], args[1]);
		}
		if (name == "-" && args.size() == 1 && args[0].type == TypeClass::INTEGER) {
			return {"duckdb_negate(" + args[0].sql + ")", TypeClass::INTEGER};
		}
		if (IsMathFunction(name, args.size())) {
			for (auto &arg : args) {
				if (!IsNumeric(arg.type) && arg.type != TypeClass::NUL) {
					Decline(name + " of a value that is not a number");
				}
			}
			if (!HasDefaultDivisionSemantics()) {
				Decline(name + " without IEEE floating point semantics");
			}
			auto canonical = name == "power" ? "pow" : name == "log" ? "log10" : name;
			std::string sql = "duckdb_" + canonical + "(";
			for (idx_t i = 0; i < args.size(); i++) {
				sql += (i > 0 ? ", " : "") + args[i].sql;
			}
			return {sql + ")", TypeClass::REAL};
		}
		if ((name == "floor" || name == "ceil" || name == "ceiling") && args.size() == 1 && IsNumeric(args[0].type)) {
			if (args[0].type == TypeClass::INTEGER) {
				return args[0];
			}
			return {std::string(name == "floor" ? "duckdb_floor(" : "duckdb_ceil(") + args[0].sql + ")",
			        TypeClass::REAL};
		}
		if (name == "sign" && args.size() == 1 && IsNumeric(args[0].type)) {
			auto &x = args[0].sql;
			return {"(CASE WHEN " + x + " > 0 THEN 1 WHEN " + x + " < 0 THEN -1 WHEN " + x + " = 0 THEN 0 END)",
			        TypeClass::INTEGER};
		}
		if ((name == "length" || name == "len" || name == "char_length" || name == "character_length") &&
		    args.size() == 1 && args[0].type == TypeClass::TEXT) {
			// SQLite's length ends the string at a NUL character
			return {"duckdb_length(" + args[0].sql + ")", TypeClass::INTEGER};
		}
		if (name == "abs" && args.size() == 1 && IsNumeric(args[0].type)) {
			return {"abs(" + args[0].sql + ")", args[0].type};
		}
		if (name == "||" && args.size() == 2 && args[0].type == TypeClass::TEXT && args[1].type == TypeClass::TEXT) {
			return {"(" + args[0].sql + " || " + args[1].sql + ")", TypeClass::TEXT};
		}
		if ((name == "~~" || name == "!~~" || name == "like" || name == "not_like") && args.size() == 2 &&
		    args[0].type == TypeClass::TEXT && args[1].type == TypeClass::TEXT) {
			bool negated = name == "!~~" || name == "not_like";
			return {std::string(negated ? "(NOT " : "(") + "duckdb_like(" + args[0].sql + ", " + args[1].sql + "))",
			        TypeClass::BOOLEAN};
		}
		Decline("the function " + name);
	}

	Written WriteAggregate(const std::string &name, const std::vector<const JSONValue *> &arguments, bool distinct,
	                       Scope scope) {
		std::string distinct_sql = distinct ? "DISTINCT " : "";
		if (name == "count_star" && arguments.empty() && !distinct) {
			return {"count(*)", TypeClass::INTEGER};
		}
		if (arguments.size() != 1) {
			Decline("the aggregate " + name + " with " + std::to_string(arguments.size()) + " arguments");
		}
		auto arg = WriteExpression(*arguments[0], scope);
		if (name == "count") {
			return {"count(" + distinct_sql + arg.sql + ")", TypeClass::INTEGER};
		}
		if (name == "min" || name == "max") {
			if (arg.type == TypeClass::NUL || arg.type == TypeClass::BOOLEAN) {
				Decline(name + " of a boolean");
			}
			return {name + "(" + distinct_sql + Binary(arg) + ")", arg.type};
		}
		if (!IsNumeric(arg.type)) {
			Decline(name + " of a value that is not a number");
		}
		if (name == "sum") {
			if (arg.type == TypeClass::INTEGER) {
				// DuckDB sums integers into a HUGEINT: the sum does not overflow
				return {"duckdb_sum(" + distinct_sql + arg.sql + ")", TypeClass::INTEGER, true};
			}
			// SQLite compensates the rounding errors of the additions, DuckDB adds the values one by one
			return {"duckdb_fsum(" + distinct_sql + arg.sql + ")", TypeClass::REAL};
		}
		if (arg.type == TypeClass::INTEGER) {
			return {"avg(" + distinct_sql + arg.sql + ")", TypeClass::REAL};
		}
		return {"duckdb_favg(" + distinct_sql + arg.sql + ")", TypeClass::REAL};
	}

private:
	Context &context;
	SQLiteTransaction &transaction;
	std::vector<Relation> relations;
	std::vector<SelectItem> select_items;
	bool in_aggregate = false;
	bool in_window = false;
	//! The names of the common table expressions being written, and of those of the queries around them
	std::vector<std::string> defined_cte_names;
	//! The relations of the queries enclosing the one being written, innermost last
	std::vector<std::vector<Relation>> outer_relations;
	//! The common table expressions visible to the query being written
	std::deque<DerivedTable> ctes;
	//! The subqueries in FROM clauses, alive while the writer is
	std::deque<DerivedTable> derived;
	idx_t subquery_count = 0;
	//! The names of the columns of the query written last
	std::vector<std::string> output_names;
};

//===--------------------------------------------------------------------===//
// SQLite functions
//===--------------------------------------------------------------------===//
bool BothIntegers(sqlite3_context *ctx, sqlite3_value **argv, int64_t &a, int64_t &b) {
	if (sqlite3_value_type(argv[0]) == SQLITE_NULL || sqlite3_value_type(argv[1]) == SQLITE_NULL) {
		sqlite3_result_null(ctx);
		return false;
	}
	if (sqlite3_value_type(argv[0]) != SQLITE_INTEGER || sqlite3_value_type(argv[1]) != SQLITE_INTEGER) {
		sqlite3_result_error(ctx, "Mismatch Type Error: a value of an integer column is not an integer", -1);
		return false;
	}
	a = sqlite3_value_int64(argv[0]);
	b = sqlite3_value_int64(argv[1]);
	return true;
}

//! The error of DuckDB's checked integer arithmetic
void OverflowError(sqlite3_context *ctx, const char *operation, int64_t a, const char *op, int64_t b) {
	auto message = std::string("Out of Range Error: Overflow in ") + operation + " of INT64 (" + std::to_string(a) +
	               " " + op + " " + std::to_string(b) + ")!";
	sqlite3_result_error(ctx, message.c_str(), -1);
}

void DuckDBNegate(sqlite3_context *ctx, int, sqlite3_value **argv) {
	if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
		sqlite3_result_null(ctx);
		return;
	}
	if (sqlite3_value_type(argv[0]) != SQLITE_INTEGER) {
		sqlite3_result_error(ctx, "Mismatch Type Error: a value of an integer column is not an integer", -1);
		return;
	}
	auto value = sqlite3_value_int64(argv[0]);
	if (value == std::numeric_limits<int64_t>::min()) {
		sqlite3_result_error(ctx, "Out of Range Error: Overflow in negation of numeric value!", -1);
		return;
	}
	sqlite3_result_int64(ctx, -value);
}

void DuckDBAdd(sqlite3_context *ctx, int, sqlite3_value **argv) {
	int64_t a, b, result;
	if (!BothIntegers(ctx, argv, a, b)) {
		return;
	}
	if (__builtin_add_overflow(a, b, &result)) {
		OverflowError(ctx, "addition", a, "+", b);
		return;
	}
	sqlite3_result_int64(ctx, result);
}

void DuckDBSubtract(sqlite3_context *ctx, int, sqlite3_value **argv) {
	int64_t a, b, result;
	if (!BothIntegers(ctx, argv, a, b)) {
		return;
	}
	if (__builtin_sub_overflow(a, b, &result)) {
		OverflowError(ctx, "subtraction", a, "-", b);
		return;
	}
	sqlite3_result_int64(ctx, result);
}

void DuckDBMultiply(sqlite3_context *ctx, int, sqlite3_value **argv) {
	int64_t a, b, result;
	if (!BothIntegers(ctx, argv, a, b)) {
		return;
	}
	if (__builtin_mul_overflow(a, b, &result)) {
		OverflowError(ctx, "multiplication", a, "*", b);
		return;
	}
	sqlite3_result_int64(ctx, result);
}

//! The length of the UTF-8 character starting with `c`
idx_t CharacterLength(unsigned char c) {
	if (c < 0x80) {
		return 1;
	}
	if ((c & 0xE0) == 0xC0) {
		return 2;
	}
	if ((c & 0xF0) == 0xE0) {
		return 3;
	}
	return (c & 0xF8) == 0xF0 ? 4 : 1;
}

//! DuckDB's LIKE: case-sensitive, `%` matches any characters and `_` one character, without escape character
bool Like(const char *s, idx_t s_len, const char *p, idx_t p_len) {
	idx_t si = 0, pi = 0;
	idx_t star_p = std::numeric_limits<idx_t>::max(), star_s = 0;
	while (si < s_len) {
		if (pi < p_len && p[pi] == '%') {
			star_p = pi++;
			star_s = si;
		} else if (pi < p_len && p[pi] == '_') {
			si += CharacterLength(static_cast<unsigned char>(s[si]));
			pi++;
		} else if (pi < p_len && p[pi] == s[si]) {
			si++;
			pi++;
		} else if (star_p != std::numeric_limits<idx_t>::max()) {
			pi = star_p + 1;
			star_s += CharacterLength(static_cast<unsigned char>(s[star_s]));
			si = star_s;
		} else {
			return false;
		}
	}
	while (pi < p_len && p[pi] == '%') {
		pi++;
	}
	return pi == p_len && si == s_len;
}

void DuckDBLike(sqlite3_context *ctx, int, sqlite3_value **argv) {
	if (sqlite3_value_type(argv[0]) == SQLITE_NULL || sqlite3_value_type(argv[1]) == SQLITE_NULL) {
		sqlite3_result_null(ctx);
		return;
	}
	auto s = reinterpret_cast<const char *>(sqlite3_value_text(argv[0]));
	auto s_len = static_cast<idx_t>(sqlite3_value_bytes(argv[0]));
	auto p = reinterpret_cast<const char *>(sqlite3_value_text(argv[1]));
	auto p_len = static_cast<idx_t>(sqlite3_value_bytes(argv[1]));
	sqlite3_result_int(ctx, Like(s, s_len, p, p_len) ? 1 : 0);
}

bool SetDouble(sqlite3_context *ctx, double result) {
	if (std::isnan(result)) {
		sqlite3_result_error(ctx,
		                     "Invalid Input Error: NaN cannot be represented in SQLite - SET "
		                     "sqlite_enable_remote_pushdown = false before attaching the database to execute the "
		                     "query in DuckDB",
		                     -1);
		return false;
	}
	sqlite3_result_double(ctx, result);
	return true;
}

void DuckDBError(sqlite3_context *ctx, int, sqlite3_value **argv) {
	auto message = reinterpret_cast<const char *>(sqlite3_value_text(argv[0]));
	sqlite3_result_error(ctx, message ? message : "", -1);
}

//! A floating point division: of a divisor of zero in the pushed down queries
void DuckDBDivide(sqlite3_context *ctx, int, sqlite3_value **argv) {
	if (sqlite3_value_type(argv[0]) == SQLITE_NULL || sqlite3_value_type(argv[1]) == SQLITE_NULL) {
		sqlite3_result_null(ctx);
		return;
	}
	SetDouble(ctx, sqlite3_value_double(argv[0]) / sqlite3_value_double(argv[1]));
}

using unary_math_t = double (*)(double);
using binary_math_t = double (*)(double, double);

void DuckDBUnaryMath(sqlite3_context *ctx, int, sqlite3_value **argv) {
	if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
		sqlite3_result_null(ctx);
		return;
	}
	auto function = reinterpret_cast<unary_math_t>(sqlite3_user_data(ctx));
	SetDouble(ctx, function(sqlite3_value_double(argv[0])));
}

void DuckDBBinaryMath(sqlite3_context *ctx, int, sqlite3_value **argv) {
	if (sqlite3_value_type(argv[0]) == SQLITE_NULL || sqlite3_value_type(argv[1]) == SQLITE_NULL) {
		sqlite3_result_null(ctx);
		return;
	}
	auto function = reinterpret_cast<binary_math_t>(sqlite3_user_data(ctx));
	SetDouble(ctx, function(sqlite3_value_double(argv[0]), sqlite3_value_double(argv[1])));
}

double MathSqrt(double x) {
	return std::sqrt(x);
}
double MathCbrt(double x) {
	return std::cbrt(x);
}
double MathExp(double x) {
	return std::exp(x);
}
double MathLn(double x) {
	return std::log(x);
}
double MathLog10(double x) {
	return std::log10(x);
}
double MathLog2(double x) {
	return std::log2(x);
}
double MathSin(double x) {
	return std::sin(x);
}
double MathCos(double x) {
	return std::cos(x);
}
double MathTan(double x) {
	return std::tan(x);
}
double MathAsin(double x) {
	return std::asin(x);
}
double MathAcos(double x) {
	return std::acos(x);
}
double MathAtan(double x) {
	return std::atan(x);
}
double MathFloor(double x) {
	return std::floor(x);
}
double MathCeil(double x) {
	return std::ceil(x);
}
double MathPow(double x, double y) {
	return std::pow(x, y);
}
double MathAtan2(double x, double y) {
	return std::atan2(x, y);
}

//! The number of Unicode code points of a string, NUL characters included
void DuckDBLength(sqlite3_context *ctx, int, sqlite3_value **argv) {
	if (sqlite3_value_type(argv[0]) == SQLITE_NULL) {
		sqlite3_result_null(ctx);
		return;
	}
	auto data = static_cast<const unsigned char *>(sqlite3_value_text(argv[0]));
	auto size = sqlite3_value_bytes(argv[0]);
	int64_t length = 0;
	for (int i = 0; i < size; i++) {
		length += (data[i] & 0xC0) != 0x80;
	}
	sqlite3_result_int64(ctx, length);
}

struct SumState {
	__int128 sum;
	bool has_value;
};

struct FloatSumState {
	double sum;
	int64_t count;
};

//! duckdb_fsum(x) / duckdb_favg(x): the values added up as DOUBLEs one by one, as DuckDB adds them
void DuckDBFloatSumStep(sqlite3_context *ctx, int, sqlite3_value **argv) {
	auto type = sqlite3_value_type(argv[0]);
	if (type == SQLITE_NULL) {
		return;
	}
	auto state = static_cast<FloatSumState *>(sqlite3_aggregate_context(ctx, sizeof(FloatSumState)));
	if (!state) {
		sqlite3_result_error_nomem(ctx);
		return;
	}
	if (type != SQLITE_INTEGER && type != SQLITE_FLOAT) {
		sqlite3_result_error(ctx, "Mismatch Type Error: a value of a numeric column is not a number", -1);
		return;
	}
	state->sum += sqlite3_value_double(argv[0]);
	state->count++;
}

template <bool AVG>
void DuckDBFloatSumFinal(sqlite3_context *ctx) {
	auto state = static_cast<FloatSumState *>(sqlite3_aggregate_context(ctx, 0));
	if (!state || state->count == 0) {
		sqlite3_result_null(ctx);
		return;
	}
	sqlite3_result_double(ctx, AVG ? state->sum / static_cast<double>(state->count) : state->sum);
}

void DuckDBSumStep(sqlite3_context *ctx, int, sqlite3_value **argv) {
	auto state = static_cast<SumState *>(sqlite3_aggregate_context(ctx, sizeof(SumState)));
	if (!state) {
		sqlite3_result_error_nomem(ctx);
		return;
	}
	auto type = sqlite3_value_type(argv[0]);
	if (type == SQLITE_NULL) {
		return;
	}
	if (type != SQLITE_INTEGER) {
		sqlite3_result_error(ctx, "Mismatch Type Error: a value of an integer column is not an integer", -1);
		return;
	}
	state->sum += sqlite3_value_int64(argv[0]);
	state->has_value = true;
}

void DuckDBSumFinal(sqlite3_context *ctx) {
	auto state = static_cast<SumState *>(sqlite3_aggregate_context(ctx, 0));
	if (!state || !state->has_value) {
		sqlite3_result_null(ctx);
		return;
	}
	auto sum = state->sum;
	if (sum >= std::numeric_limits<int64_t>::min() && sum <= std::numeric_limits<int64_t>::max()) {
		sqlite3_result_int64(ctx, static_cast<int64_t>(sum));
		return;
	}
	// a sum outside of the range of a BIGINT is returned as text, which DuckDB reads into its HUGEINT
	bool negative = sum < 0;
	unsigned __int128 magnitude = negative ? -static_cast<unsigned __int128>(sum) : static_cast<unsigned __int128>(sum);
	std::string digits;
	while (magnitude > 0) {
		digits += static_cast<char>('0' + static_cast<int>(magnitude % 10));
		magnitude /= 10;
	}
	if (negative) {
		digits += '-';
	}
	std::string text(digits.rbegin(), digits.rend());
	sqlite3_result_text(ctx, text.c_str(), static_cast<int>(text.size()), SQLITE_TRANSIENT);
}

} // namespace

void RegisterPushdownFunctions(sqlite3 *db) {
	auto flags = SQLITE_UTF8 | SQLITE_DETERMINISTIC | SQLITE_INNOCUOUS;
	sqlite3_create_function(db, "duckdb_add", 2, flags, nullptr, DuckDBAdd, nullptr, nullptr);
	sqlite3_create_function(db, "duckdb_subtract", 2, flags, nullptr, DuckDBSubtract, nullptr, nullptr);
	sqlite3_create_function(db, "duckdb_multiply", 2, flags, nullptr, DuckDBMultiply, nullptr, nullptr);
	sqlite3_create_function(db, "duckdb_like", 2, flags, nullptr, DuckDBLike, nullptr, nullptr);
	sqlite3_create_function(db, "duckdb_sum", 1, flags, nullptr, nullptr, DuckDBSumStep, DuckDBSumFinal);
	sqlite3_create_function(db, "duckdb_fsum", 1, flags, nullptr, nullptr, DuckDBFloatSumStep,
	                        DuckDBFloatSumFinal<false>);
	sqlite3_create_function(db, "duckdb_favg", 1, flags, nullptr, nullptr, DuckDBFloatSumStep,
	                        DuckDBFloatSumFinal<true>);
	sqlite3_create_function(db, "duckdb_divide", 2, flags, nullptr, DuckDBDivide, nullptr, nullptr);
	sqlite3_create_function(db, "duckdb_negate", 1, flags, nullptr, DuckDBNegate, nullptr, nullptr);
	sqlite3_create_function(db, "duckdb_length", 1, flags, nullptr, DuckDBLength, nullptr, nullptr);
	const std::pair<const char *, unary_math_t> unary[] = {
	    {"duckdb_sqrt", MathSqrt},   {"duckdb_cbrt", MathCbrt}, {"duckdb_exp", MathExp},   {"duckdb_ln", MathLn},
	    {"duckdb_log10", MathLog10}, {"duckdb_log2", MathLog2}, {"duckdb_sin", MathSin},   {"duckdb_cos", MathCos},
	    {"duckdb_tan", MathTan},     {"duckdb_asin", MathAsin}, {"duckdb_acos", MathAcos}, {"duckdb_atan", MathAtan},
	    {"duckdb_floor", MathFloor}, {"duckdb_ceil", MathCeil}};
	for (auto &function : unary) {
		sqlite3_create_function(db, function.first, 1, flags, reinterpret_cast<void *>(function.second),
		                        DuckDBUnaryMath, nullptr, nullptr);
	}
	const std::pair<const char *, binary_math_t> binary[] = {{"duckdb_pow", MathPow}, {"duckdb_atan2", MathAtan2}};
	for (auto &function : binary) {
		sqlite3_create_function(db, function.first, 2, flags, reinterpret_cast<void *>(function.second),
		                        DuckDBBinaryMath, nullptr, nullptr);
	}
	// not deterministic: SQLite must not evaluate it before it is reached
	sqlite3_create_function(db, "duckdb_error", 1, SQLITE_UTF8 | SQLITE_INNOCUOUS, nullptr, DuckDBError, nullptr,
	                        nullptr);
}

//! Removes the positions in the query text, which do not change what the query does
void RemoveQueryLocations(JSONValue &value) {
	auto &members = value.members;
	members.erase(std::remove_if(members.begin(), members.end(),
	                             [](const std::pair<std::string, JSONValue> &member) {
		                             return member.first == "query_location" || member.first == "query_location_length";
	                             }),
	              members.end());
	for (auto &member : members) {
		RemoveQueryLocations(member.second);
	}
	for (auto &item : value.items) {
		RemoveQueryLocations(item);
	}
}

bool TranslatePushdownQuery(Context &context, SQLiteTransaction &transaction, std::string_view json,
                            PushdownTranslation &result, std::string &reason) {
	auto node = JSONValue::Parse(json);
	RemoveQueryLocations(node);
	auto type = node.GetString("type");
	try {
		PushdownWriter writer(context, transaction);
		if (type == "INSERT_QUERY_NODE" || type == "UPDATE_QUERY_NODE" || type == "DELETE_QUERY_NODE") {
			result.modifies = true;
			result.sql = writer.WriteModification(node, result);
		} else {
			result.sql = writer.WriteQuery(node);
		}
		return true;
	} catch (NotPushable &ex) {
		result = PushdownTranslation();
		reason = ex.reason;
		return false;
	}
}

} // namespace sqlite_scanner
