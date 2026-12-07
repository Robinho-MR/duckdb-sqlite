#include "sqlite_pushdown.hpp"

#include "sqlite_catalog.hpp"
#include "sqlite_db.hpp"
#include "sqlite_scan.hpp"
#include "sqlite3.h"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <map>
#include <optional>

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
};

struct SelectItem {
	Written written;
	//! The alias the query gives the column, empty when it has none
	std::string alias;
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
	static bool IsPlainScan(const JSONValue &node) {
		if (node.GetString("type") != "SELECT_NODE" || node.Get("group_expressions") || node.Get("having")) {
			return false;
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

private:
	//===--------------------------------------------------------------------===//
	// Query nodes
	//===--------------------------------------------------------------------===//
	std::string WriteQueryNode(const JSONValue &node, std::vector<TypeClass> &types) {
		auto type = node.GetString("type");
		if (!node.GetItems("cte_map").empty() || (node.Get("cte_map") && !node.Get("cte_map")->members.empty())) {
			Decline("common table expressions");
		}
		if (type == "SELECT_NODE") {
			return WriteSelectNode(node, types);
		}
		if (type == "SET_OPERATION_NODE") {
			return WriteSetOperationNode(node, types);
		}
		Decline("a query of type " + type);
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
		auto &children = node.GetItems("children");
		if (children.size() < 2) {
			Decline("a set operation without two inputs");
		}
		for (idx_t i = 0; i < children.size(); i++) {
			auto &child = children[i];
			if (child.GetString("type") != "SELECT_NODE" || !child.GetItems("modifiers").empty()) {
				Decline("a set operation of queries that are not plain SELECTs");
			}
			std::vector<TypeClass> child_types;
			auto child_sql = WriteSelectNode(child, child_types, true);
			if (i == 0) {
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
		if (from_table) {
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
			select_items.push_back(std::move(item));
		}
		if (select_items.empty()) {
			Decline("a query without columns");
		}
		std::string sql = distinct ? "SELECT DISTINCT " : "SELECT ";
		for (idx_t i = 0; i < select_items.size(); i++) {
			auto &item = select_items[i];
			types.push_back(item.written.type);
			sql += i > 0 ? ", " : "";
			sql += distinct || set_operation_input ? Binary(item.written) : item.written.sql;
			sql += " AS " + utils::Quote("c" + std::to_string(i));
		}
		if (from_table) {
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

	std::string WriteBaseTable(const JSONValue &ref) {
		auto schema = ref.GetString("schema_name");
		if (!ref.GetString("catalog_name").empty() || (!schema.empty() && !utils::CIEquals(schema, "main"))) {
			Decline("a table of another catalog or schema");
		}
		auto qualified = ref.Get("qualified_name");
		if (qualified && qualified->GetItems("path").size() > 2) {
			Decline("a table of a nested schema");
		}
		auto table_name = ref.GetString("table_name");
		auto entry = transaction.GetEntry(context, table_name, "table");
		auto table = dynamic_cast<SQLiteTable *>(entry);
		if (!table) {
			Decline("the view or unknown table " + table_name);
		}
		auto &info = table->GetInfo();
		auto alias = ref.GetString("alias");
		Relation relation;
		relation.binding = alias.empty() ? info.name : alias;
		relation.info = &info;
		for (auto &existing : relations) {
			if (utils::CIEquals(existing.binding, relation.binding)) {
				Decline("two tables named " + relation.binding);
			}
		}
		relations.push_back(relation);
		auto sql = utils::Quote(info.name);
		if (!alias.empty()) {
			sql += " AS " + utils::Quote(alias);
		}
		return sql;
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
			if (!relation_name.empty() && !utils::CIEquals(relation.binding, relation_name)) {
				continue;
			}
			found = true;
			for (auto &column : relation.info->columns) {
				SelectItem item;
				item.written = WriteColumn(relation, column);
				item.alias = column.name;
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
		Decline("the column " + name);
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
			auto type = select_items[position - 1].written.type;
			return std::to_string(position) + (type == TypeClass::TEXT ? " COLLATE BINARY" : "");
		}
		return Binary(WriteExpression(expr, Scope::ORDER));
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
			static const std::map<std::string, const char *> OPERATORS = {{"COMPARE_EQUAL", "="},
			                                                              {"COMPARE_NOTEQUAL", "<>"},
			                                                              {"COMPARE_LESSTHAN", "<"},
			                                                              {"COMPARE_GREATERTHAN", ">"},
			                                                              {"COMPARE_LESSTHANOREQUALTO", "<="},
			                                                              {"COMPARE_GREATERTHANOREQUALTO", ">="},
			                                                              {"COMPARE_DISTINCT_FROM", "IS NOT"},
			                                                              {"COMPARE_NOT_DISTINCT_FROM", "IS"}};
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
		Decline("an expression of class " + expression_class);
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
		}
		if ((name == "+" || name == "-" || name == "*") && args.size() == 2) {
			if (args[0].type != TypeClass::INTEGER || args[1].type != TypeClass::INTEGER) {
				// integer arithmetic fails on overflow in both: other types round and overflow differently
				Decline("arithmetic on values that are not integers");
			}
			const char *function = name == "+" ? "duckdb_add(" : name == "-" ? "duckdb_subtract(" : "duckdb_multiply(";
			return {function + args[0].sql + ", " + args[1].sql + ")", TypeClass::INTEGER};
		}
		if (name == "-" && args.size() == 1 && args[0].type == TypeClass::INTEGER) {
			return {"duckdb_subtract(0, " + args[0].sql + ")", TypeClass::INTEGER};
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
				return {"duckdb_sum(" + distinct_sql + arg.sql + ")", TypeClass::INTEGER};
			}
			return {"sum(" + distinct_sql + arg.sql + ")", TypeClass::REAL};
		}
		return {"avg(" + distinct_sql + arg.sql + ")", TypeClass::REAL};
	}

private:
	Context &context;
	SQLiteTransaction &transaction;
	std::vector<Relation> relations;
	std::vector<SelectItem> select_items;
	bool in_aggregate = false;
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

void DuckDBAdd(sqlite3_context *ctx, int, sqlite3_value **argv) {
	int64_t a, b, result;
	if (!BothIntegers(ctx, argv, a, b)) {
		return;
	}
	if (__builtin_add_overflow(a, b, &result)) {
		sqlite3_result_error(ctx, "Out of Range Error: Overflow in addition of INT64", -1);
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
		sqlite3_result_error(ctx, "Out of Range Error: Overflow in subtraction of INT64", -1);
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
		sqlite3_result_error(ctx, "Out of Range Error: Overflow in multiplication of INT64", -1);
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

struct SumState {
	__int128 sum;
	bool has_value;
};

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
}

bool TranslatePushdownQuery(Context &context, SQLiteTransaction &transaction, std::string_view json, std::string &sql,
                            std::string &reason) {
	auto node = JSONValue::Parse(json);
	try {
		PushdownWriter writer(context, transaction);
		sql = writer.WriteQuery(node);
		return true;
	} catch (NotPushable &ex) {
		reason = ex.reason;
		return false;
	}
}

} // namespace sqlite_scanner
