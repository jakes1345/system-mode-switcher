// Minimal, strict TOML reader for the citadel config files.
//
// Covers the TOML features a hand-written config plausibly uses: tables,
// arrays of tables, dotted/quoted keys, basic/literal/multi-line strings,
// integers, floats, booleans, arrays and inline tables. Date-times are kept
// as strings. Tables keep their key order (profile order matters in the UI).
//
// The root hub parses the desktop user's file with it, so input is untrusted:
// nesting depth and integer ranges are bounded and every error is reported
// instead of guessed around.
#pragma once

#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <memory>

namespace toml {

class Value;
using ValuePtr = std::shared_ptr<Value>;

class Value {
public:
    enum class Type { Table, Array, String, Integer, Float, Boolean, DateTime };

    explicit Value(Type t = Type::Table) : type(t) {}

    Type type;
    QString str;      // String, DateTime
    qint64 integer = 0;
    double real = 0;
    bool boolean = false;

    QStringList keys;                 // Table: insertion order
    QHash<QString, ValuePtr> table;   // Table
    QList<ValuePtr> array;            // Array

    // Parser bookkeeping
    bool explicitlyDefined = false;   // [header] seen for this table
    bool sealed = false;              // inline table / static array: no later additions
    bool arrayOfTables = false;       // created by [[header]]

    bool isTable() const { return type == Type::Table; }
    bool isArray() const { return type == Type::Array; }
    bool isString() const { return type == Type::String; }

    const Value* get(const QString& key) const;

    // Python-style truthiness, used where the Python code did bool(value)
    bool truthy() const;
    // Scalar rendered as text (strings as-is), for fields that expect a string
    QString toText() const;
    // Python int(value) for ints, floats and numeric strings; false if not convertible
    bool toInt(qint64* out) const;
};

// Parse a whole document. Returns nullptr and sets *error on failure.
ValuePtr parse(const QByteArray& utf8, QString* error);

}  // namespace toml
