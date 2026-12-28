#include "core/toml.h"

#include <QStringDecoder>
#include <cmath>
#include <limits>

namespace toml {

const Value* Value::get(const QString& key) const
{
    if (type != Type::Table)
        return nullptr;
    auto it = table.constFind(key);
    return it == table.constEnd() ? nullptr : it->get();
}

bool Value::truthy() const
{
    switch (type) {
    case Type::Boolean: return boolean;
    case Type::Integer: return integer != 0;
    case Type::Float: return real != 0;
    case Type::String:
    case Type::DateTime: return !str.isEmpty();
    case Type::Array: return !array.isEmpty();
    case Type::Table: return !keys.isEmpty();
    }
    return false;
}

QString Value::toText() const
{
    switch (type) {
    case Type::String:
    case Type::DateTime: return str;
    case Type::Integer: return QString::number(integer);
    case Type::Float: return QString::number(real);
    case Type::Boolean: return boolean ? QStringLiteral("True") : QStringLiteral("False");
    case Type::Array: return QStringLiteral("[...]");
    case Type::Table: return QStringLiteral("{...}");
    }
    return {};
}

bool Value::toInt(qint64* out) const
{
    switch (type) {
    case Type::Integer: *out = integer; return true;
    case Type::Boolean: *out = boolean ? 1 : 0; return true;
    case Type::Float:
        if (!std::isfinite(real) || std::fabs(real) > 9.0e18)
            return false;
        *out = static_cast<qint64>(real);  // int() truncates toward zero
        return true;
    case Type::String: {
        // int("  42 ") and int("1_000") work in Python; int("10; reboot") does not
        QString s = str.trimmed();
        if (s.isEmpty())
            return false;
        int i = 0;
        if (s[0] == u'+' || s[0] == u'-')
            i = 1;
        if (i >= s.size())
            return false;
        bool prevDigit = false;
        QString digits = s.left(i);
        for (; i < s.size(); ++i) {
            QChar c = s[i];
            if (c >= u'0' && c <= u'9') {
                digits += c;
                prevDigit = true;
            } else if (c == u'_' && prevDigit && i + 1 < s.size() && s[i + 1].isDigit()) {
                prevDigit = false;
            } else {
                return false;
            }
        }
        bool ok = false;
        qint64 v = digits.toLongLong(&ok);
        if (!ok)
            return false;
        *out = v;
        return true;
    }
    default:
        return false;
    }
}

namespace {

constexpr int kMaxDepth = 64;

class Parser {
public:
    explicit Parser(QString text) : s(std::move(text)) {}

    ValuePtr run(QString* error)
    {
        root = std::make_shared<Value>(Value::Type::Table);
        current = root.get();
        if (!document()) {
            if (error)
                *error = err;
            return nullptr;
        }
        return root;
    }

private:
    QString s;
    int pos = 0;
    int line = 1;
    QString err;
    ValuePtr root;
    Value* current = nullptr;

    bool eof() const { return pos >= s.size(); }
    QChar peek(int off = 0) const { return pos + off < s.size() ? s[pos + off] : QChar(); }

    bool fail(const QString& msg)
    {
        if (err.isEmpty())
            err = QStringLiteral("line %1: %2").arg(line).arg(msg);
        return false;
    }

    void skipWs()
    {
        while (!eof() && (peek() == u' ' || peek() == u'\t'))
            ++pos;
    }

    void skipComment()
    {
        if (peek() == u'#')
            while (!eof() && peek() != u'\n')
                ++pos;
    }

    // Consumes one newline if present
    bool newline()
    {
        if (peek() == u'\n') {
            ++pos;
            ++line;
            return true;
        }
        if (peek() == u'\r' && peek(1) == u'\n') {
            pos += 2;
            ++line;
            return true;
        }
        return false;
    }

    // Whitespace, comments and newlines (between statements / inside arrays)
    bool skipBlank()
    {
        for (;;) {
            skipWs();
            skipComment();
            if (newline())
                continue;
            if (peek() == u'\r')
                return fail(QStringLiteral("bare carriage return"));
            return true;
        }
    }

    bool endOfLine()
    {
        skipWs();
        skipComment();
        if (eof() || newline())
            return true;
        return fail(QStringLiteral("expected end of line, found '%1'").arg(peek()));
    }

    bool document()
    {
        for (;;) {
            if (!skipBlank())
                return false;
            if (eof())
                return true;
            if (peek() == u'[') {
                bool ok = peek(1) == u'[' ? arrayTableHeader() : tableHeader();
                if (!ok || !endOfLine())
                    return false;
            } else {
                if (!keyValue(current, 0) || !endOfLine())
                    return false;
            }
        }
    }

    static bool isBareKeyChar(QChar c)
    {
        return (c >= u'A' && c <= u'Z') || (c >= u'a' && c <= u'z') || (c >= u'0' && c <= u'9')
            || c == u'_' || c == u'-';
    }

    bool keyPart(QString* out)
    {
        skipWs();
        if (peek() == u'"') {
            if (peek(1) == u'"' && peek(2) == u'"')
                return fail(QStringLiteral("multi-line string used as a key"));
            return basicString(out);
        }
        if (peek() == u'\'') {
            if (peek(1) == u'\'' && peek(2) == u'\'')
                return fail(QStringLiteral("multi-line string used as a key"));
            return literalString(out);
        }
        int start = pos;
        while (!eof() && isBareKeyChar(peek()))
            ++pos;
        if (pos == start)
            return fail(QStringLiteral("expected a key"));
        *out = s.mid(start, pos - start);
        return true;
    }

    bool key(QStringList* parts)
    {
        for (;;) {
            QString part;
            if (!keyPart(&part))
                return false;
            parts->append(part);
            skipWs();
            if (peek() != u'.')
                return true;
            ++pos;
        }
    }

    // Walk/create intermediate tables for a header path
    Value* descend(Value* from, const QString& name, bool markDotted)
    {
        auto it = from->table.find(name);
        if (it == from->table.end()) {
            auto t = std::make_shared<Value>(Value::Type::Table);
            t->explicitlyDefined = false;
            t->sealed = false;
            if (markDotted)
                t->arrayOfTables = false;
            from->keys.append(name);
            from->table.insert(name, t);
            return t.get();
        }
        Value* v = it->get();
        if (v->isArray() && v->arrayOfTables && !v->array.isEmpty())
            return v->array.last().get();
        if (!v->isTable()) {
            fail(QStringLiteral("key '%1' is not a table").arg(name));
            return nullptr;
        }
        if (v->sealed) {
            fail(QStringLiteral("cannot extend inline table '%1'").arg(name));
            return nullptr;
        }
        return v;
    }

    bool tableHeader()
    {
        ++pos;  // [
        QStringList parts;
        if (!key(&parts))
            return false;
        skipWs();
        if (peek() != u']')
            return fail(QStringLiteral("expected ']'"));
        ++pos;
        Value* t = root.get();
        for (int i = 0; i < parts.size() - 1; ++i)
            if (!(t = descend(t, parts[i], false)))
                return false;
        const QString& last = parts.last();
        auto it = t->table.find(last);
        if (it == t->table.end()) {
            auto nt = std::make_shared<Value>(Value::Type::Table);
            nt->explicitlyDefined = true;
            t->keys.append(last);
            t->table.insert(last, nt);
            current = nt.get();
            return true;
        }
        Value* v = it->get();
        if (!v->isTable() || v->sealed)
            return fail(QStringLiteral("cannot redefine '%1' as a table").arg(parts.join(u'.')));
        if (v->explicitlyDefined)
            return fail(QStringLiteral("table '%1' defined twice").arg(parts.join(u'.')));
        v->explicitlyDefined = true;
        current = v;
        return true;
    }

    bool arrayTableHeader()
    {
        pos += 2;  // [[
        QStringList parts;
        if (!key(&parts))
            return false;
        skipWs();
        if (peek() != u']' || peek(1) != u']')
            return fail(QStringLiteral("expected ']]'"));
        pos += 2;
        Value* t = root.get();
        for (int i = 0; i < parts.size() - 1; ++i)
            if (!(t = descend(t, parts[i], false)))
                return false;
        const QString& last = parts.last();
        auto it = t->table.find(last);
        Value* arr;
        if (it == t->table.end()) {
            auto na = std::make_shared<Value>(Value::Type::Array);
            na->arrayOfTables = true;
            t->keys.append(last);
            t->table.insert(last, na);
            arr = na.get();
        } else {
            arr = it->get();
            if (!arr->isArray() || !arr->arrayOfTables)
                return fail(QStringLiteral("'%1' is not an array of tables").arg(parts.join(u'.')));
        }
        auto nt = std::make_shared<Value>(Value::Type::Table);
        nt->explicitlyDefined = true;
        arr->array.append(nt);
        current = nt.get();
        return true;
    }

    bool keyValue(Value* target, int depth)
    {
        QStringList parts;
        if (!key(&parts))
            return false;
        skipWs();
        if (peek() != u'=')
            return fail(QStringLiteral("expected '=' after key"));
        ++pos;
        skipWs();
        Value* t = target;
        for (int i = 0; i < parts.size() - 1; ++i) {
            auto it = t->table.find(parts[i]);
            if (it == t->table.end()) {
                auto nt = std::make_shared<Value>(Value::Type::Table);
                t->keys.append(parts[i]);
                t->table.insert(parts[i], nt);
                t = nt.get();
            } else {
                Value* v = it->get();
                if (!v->isTable() || v->sealed)
                    return fail(QStringLiteral("key '%1' is not an extendable table").arg(parts[i]));
                t = v;
            }
        }
        const QString& last = parts.last();
        if (t->table.contains(last))
            return fail(QStringLiteral("duplicate key '%1'").arg(parts.join(u'.')));
        ValuePtr v;
        if (!value(&v, depth))
            return false;
        t->keys.append(last);
        t->table.insert(last, v);
        return true;
    }

    bool value(ValuePtr* out, int depth)
    {
        if (depth > kMaxDepth)
            return fail(QStringLiteral("nesting too deep"));
        QChar c = peek();
        if (c == u'"') {
            auto v = std::make_shared<Value>(Value::Type::String);
            bool ok = (peek(1) == u'"' && peek(2) == u'"') ? multiBasicString(&v->str) : basicString(&v->str);
            *out = v;
            return ok;
        }
        if (c == u'\'') {
            auto v = std::make_shared<Value>(Value::Type::String);
            bool ok = (peek(1) == u'\'' && peek(2) == u'\'') ? multiLiteralString(&v->str) : literalString(&v->str);
            *out = v;
            return ok;
        }
        if (c == u'[')
            return arrayValue(out, depth);
        if (c == u'{')
            return inlineTable(out, depth);
        if (s.mid(pos, 4) == u"true" && !isBareKeyChar(peek(4))) {
            auto v = std::make_shared<Value>(Value::Type::Boolean);
            v->boolean = true;
            pos += 4;
            *out = v;
            return true;
        }
        if (s.mid(pos, 5) == u"false" && !isBareKeyChar(peek(5))) {
            auto v = std::make_shared<Value>(Value::Type::Boolean);
            pos += 5;
            *out = v;
            return true;
        }
        return numberOrDate(out);
    }

    bool controlCharOk(QChar c) const
    {
        ushort u = c.unicode();
        return !((u < 0x20 && u != u'\t') || u == 0x7f);
    }

    bool escape(QString* out)
    {
        ++pos;  // backslash
        QChar c = peek();
        ++pos;
        switch (c.unicode()) {
        case 'b': out->append(QChar(0x08)); return true;
        case 't': out->append(u'\t'); return true;
        case 'n': out->append(u'\n'); return true;
        case 'f': out->append(QChar(0x0c)); return true;
        case 'r': out->append(u'\r'); return true;
        case '"': out->append(u'"'); return true;
        case '\\': out->append(u'\\'); return true;
        case 'u':
        case 'U': {
            int n = c == u'u' ? 4 : 8;
            if (pos + n > s.size())
                return fail(QStringLiteral("truncated unicode escape"));
            bool ok = false;
            uint cp = s.mid(pos, n).toUInt(&ok, 16);
            if (!ok || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
                return fail(QStringLiteral("invalid unicode escape"));
            for (int i = 0; i < n; ++i)
                if (!isxdigit(s[pos + i].toLatin1()))
                    return fail(QStringLiteral("invalid unicode escape"));
            pos += n;
            char32_t ch = cp;
            out->append(QString::fromUcs4(&ch, 1));
            return true;
        }
        default:
            return fail(QStringLiteral("invalid escape '\\%1'").arg(c));
        }
    }

    bool basicString(QString* out)
    {
        ++pos;  // "
        for (;;) {
            if (eof() || peek() == u'\n' || peek() == u'\r')
                return fail(QStringLiteral("unterminated string"));
            QChar c = peek();
            if (c == u'"') {
                ++pos;
                return true;
            }
            if (c == u'\\') {
                if (!escape(out))
                    return false;
                continue;
            }
            if (!controlCharOk(c))
                return fail(QStringLiteral("control character in string"));
            out->append(c);
            ++pos;
        }
    }

    bool literalString(QString* out)
    {
        ++pos;  // '
        int start = pos;
        for (;;) {
            if (eof() || peek() == u'\n' || peek() == u'\r')
                return fail(QStringLiteral("unterminated string"));
            if (peek() == u'\'') {
                *out = s.mid(start, pos - start);
                ++pos;
                return true;
            }
            if (!controlCharOk(peek()))
                return fail(QStringLiteral("control character in string"));
            ++pos;
        }
    }

    bool multiBasicString(QString* out)
    {
        pos += 3;
        newline();  // a newline right after the opening quotes is trimmed
        for (;;) {
            if (eof())
                return fail(QStringLiteral("unterminated multi-line string"));
            QChar c = peek();
            if (c == u'"' && peek(1) == u'"' && peek(2) == u'"') {
                // Up to two extra quotes belong to the content: """a""""" -> a""
                int extra = 0;
                while (extra < 2 && peek(3 + extra) == u'"')
                    ++extra;
                out->append(QString(extra, u'"'));
                pos += 3 + extra;
                return true;
            }
            if (c == u'\\') {
                // Line-ending backslash: drop it and all whitespace/newlines after it
                int p = pos + 1;
                while (p < s.size() && (s[p] == u' ' || s[p] == u'\t'))
                    ++p;
                if (p < s.size() && (s[p] == u'\n' || (s[p] == u'\r' && p + 1 < s.size() && s[p + 1] == u'\n'))) {
                    pos = p;
                    for (;;) {
                        skipWs();
                        if (!newline())
                            break;
                    }
                    continue;
                }
                if (!escape(out))
                    return false;
                continue;
            }
            if (newline()) {
                out->append(u'\n');
                continue;
            }
            if (!controlCharOk(c))
                return fail(QStringLiteral("control character in string"));
            out->append(c);
            ++pos;
        }
    }

    bool multiLiteralString(QString* out)
    {
        pos += 3;
        newline();
        for (;;) {
            if (eof())
                return fail(QStringLiteral("unterminated multi-line string"));
            QChar c = peek();
            if (c == u'\'' && peek(1) == u'\'' && peek(2) == u'\'') {
                int extra = 0;
                while (extra < 2 && peek(3 + extra) == u'\'')
                    ++extra;
                out->append(QString(extra, u'\''));
                pos += 3 + extra;
                return true;
            }
            if (newline()) {
                out->append(u'\n');
                continue;
            }
            if (!controlCharOk(c))
                return fail(QStringLiteral("control character in string"));
            out->append(c);
            ++pos;
        }
    }

    bool arrayValue(ValuePtr* out, int depth)
    {
        ++pos;  // [
        auto arr = std::make_shared<Value>(Value::Type::Array);
        arr->sealed = true;
        for (;;) {
            if (!skipBlank())
                return false;
            if (peek() == u']') {
                ++pos;
                break;
            }
            ValuePtr item;
            if (!value(&item, depth + 1))
                return false;
            arr->array.append(item);
            if (!skipBlank())
                return false;
            if (peek() == u',') {
                ++pos;
                continue;
            }
            if (peek() == u']') {
                ++pos;
                break;
            }
            return fail(QStringLiteral("expected ',' or ']' in array"));
        }
        *out = arr;
        return true;
    }

    static void sealAll(Value* v)
    {
        v->sealed = true;
        for (const auto& child : std::as_const(v->table))
            if (child->isTable())
                sealAll(child.get());
    }

    bool inlineTable(ValuePtr* out, int depth)
    {
        ++pos;  // {
        auto t = std::make_shared<Value>(Value::Type::Table);
        t->explicitlyDefined = true;
        skipWs();
        if (peek() == u'}') {
            ++pos;
        } else {
            for (;;) {
                if (!keyValue(t.get(), depth + 1))
                    return false;
                skipWs();
                if (peek() == u',') {
                    ++pos;
                    skipWs();
                    continue;
                }
                if (peek() == u'}') {
                    ++pos;
                    break;
                }
                return fail(QStringLiteral("expected ',' or '}' in inline table"));
            }
        }
        sealAll(t.get());
        *out = t;
        return true;
    }

    static bool digitsWithUnderscores(const QString& d, bool (*isDigit)(QChar))
    {
        if (d.isEmpty() || d.front() == u'_' || d.back() == u'_')
            return false;
        for (int i = 0; i < d.size(); ++i) {
            if (d[i] == u'_') {
                if (d[i + 1] == u'_')
                    return false;
            } else if (!isDigit(d[i])) {
                return false;
            }
        }
        return true;
    }

    bool numberOrDate(ValuePtr* out)
    {
        int start = pos;
        auto tokenChar = [](QChar c) {
            return c.isLetterOrNumber() || c == u'_' || c == u'+' || c == u'-' || c == u'.' || c == u':';
        };
        while (!eof() && tokenChar(peek()))
            ++pos;
        // "1979-05-27 07:32:00": a space may separate date and time
        if (pos - start == 10 && peek() == u' ' && peek(1).isDigit() && peek(2).isDigit() && peek(3) == u':') {
            ++pos;
            while (!eof() && tokenChar(peek()))
                ++pos;
        }
        QString tok = s.mid(start, pos - start);
        if (tok.isEmpty())
            return fail(QStringLiteral("expected a value"));

        auto isDec = [](QChar c) { return c >= u'0' && c <= u'9'; };
        // Date-times: kept as text
        if ((tok.size() >= 10 && isDec(tok[0]) && isDec(tok[3]) && tok[4] == u'-' && tok[7] == u'-')
            || (tok.size() >= 8 && isDec(tok[0]) && isDec(tok[1]) && tok[2] == u':')) {
            auto v = std::make_shared<Value>(Value::Type::DateTime);
            v->str = tok;
            *out = v;
            return true;
        }

        QString body = tok;
        if (body == u"inf" || body == u"+inf" || body == u"-inf" || body == u"nan" || body == u"+nan"
            || body == u"-nan") {
            auto v = std::make_shared<Value>(Value::Type::Float);
            if (body.endsWith(u"nan"))
                v->real = std::numeric_limits<double>::quiet_NaN();
            else
                v->real = body.startsWith(u'-') ? -std::numeric_limits<double>::infinity()
                                                 : std::numeric_limits<double>::infinity();
            *out = v;
            return true;
        }

        // Prefixed integers (no sign allowed)
        if (body.size() > 2 && body[0] == u'0' && (body[1] == u'x' || body[1] == u'o' || body[1] == u'b')) {
            int base = body[1] == u'x' ? 16 : body[1] == u'o' ? 8 : 2;
            QString d = body.mid(2);
            bool (*check)(QChar) = base == 16 ? +[](QChar c) { return isxdigit(c.toLatin1()) != 0 && c.unicode() < 128; }
                                 : base == 8  ? +[](QChar c) { return c >= u'0' && c <= u'7'; }
                                              : +[](QChar c) { return c == u'0' || c == u'1'; };
            if (!digitsWithUnderscores(d, check))
                return fail(QStringLiteral("invalid number '%1'").arg(tok));
            d.remove(u'_');
            bool ok = false;
            qulonglong u = d.toULongLong(&ok, base);
            if (!ok || u > static_cast<qulonglong>(std::numeric_limits<qint64>::max()))
                return fail(QStringLiteral("integer out of range '%1'").arg(tok));
            auto v = std::make_shared<Value>(Value::Type::Integer);
            v->integer = static_cast<qint64>(u);
            *out = v;
            return true;
        }

        QString sign;
        if (body.startsWith(u'+') || body.startsWith(u'-')) {
            sign = body.left(1);
            body = body.mid(1);
        }
        int expAt = -1;
        for (int i = 0; i < body.size(); ++i)
            if (body[i] == u'e' || body[i] == u'E') {
                expAt = i;
                break;
            }
        QString mantissa = expAt >= 0 ? body.left(expAt) : body;
        QString exponent = expAt >= 0 ? body.mid(expAt + 1) : QString();
        int dot = mantissa.indexOf(u'.');
        QString intPart = dot >= 0 ? mantissa.left(dot) : mantissa;
        QString fracPart = dot >= 0 ? mantissa.mid(dot + 1) : QString();

        auto decCheck = +[](QChar c) { return c >= u'0' && c <= u'9'; };
        if (!digitsWithUnderscores(intPart, decCheck))
            return fail(QStringLiteral("invalid number '%1'").arg(tok));
        QString intDigits = QString(intPart).remove(u'_');
        if (intDigits.size() > 1 && intDigits[0] == u'0')
            return fail(QStringLiteral("leading zero in '%1'").arg(tok));

        if (dot < 0 && expAt < 0) {
            bool ok = false;
            qint64 n = (sign + intDigits).toLongLong(&ok);
            if (!ok)
                return fail(QStringLiteral("integer out of range '%1'").arg(tok));
            auto v = std::make_shared<Value>(Value::Type::Integer);
            v->integer = n;
            *out = v;
            return true;
        }
        if (dot >= 0 && !digitsWithUnderscores(fracPart, decCheck))
            return fail(QStringLiteral("invalid float '%1'").arg(tok));
        if (expAt >= 0) {
            QString e = exponent;
            if (e.startsWith(u'+') || e.startsWith(u'-'))
                e = e.mid(1);
            if (!digitsWithUnderscores(e, decCheck))
                return fail(QStringLiteral("invalid float '%1'").arg(tok));
        }
        QString text = sign + intDigits;
        if (dot >= 0)
            text += u'.' + QString(fracPart).remove(u'_');
        if (expAt >= 0)
            text += u'e' + QString(exponent).remove(u'_');
        bool ok = false;
        double d = text.toDouble(&ok);
        if (!ok)
            return fail(QStringLiteral("invalid float '%1'").arg(tok));
        auto v = std::make_shared<Value>(Value::Type::Float);
        v->real = d;
        *out = v;
        return true;
    }
};

}  // namespace

ValuePtr parse(const QByteArray& utf8, QString* error)
{
    QStringDecoder decode(QStringDecoder::Utf8);
    QString text = decode(utf8);
    if (decode.hasError()) {
        if (error)
            *error = QStringLiteral("file is not valid UTF-8");
        return nullptr;
    }
    if (text.startsWith(QChar(0xFEFF)))
        text.remove(0, 1);
    return Parser(std::move(text)).run(error);
}

}  // namespace toml
