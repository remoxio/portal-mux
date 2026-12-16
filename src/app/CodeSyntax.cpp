#include "app/CodeSyntax.h"

#include <QRegularExpression>

#include <algorithm>

namespace syntax {

namespace {

enum State { None = 0, InComment = 1, InTag = 2 };

struct Rules {
    QRegularExpression token; // the earliest match wins, so a "#" in a string stays the string's
    QString commentEnd;       // of a "block" match
};

const Rules& rules(Language language)
{
    static const Rules xml{QRegularExpression(QStringLiteral(
                               R"((?<block><!--)|(?<open></?[\w:.-]+|<\?[\w:.-]+)|(?<close>/?>|\?>)|(?<attr>[\w:.-]+(?=\s*=))|(?<value>"[^"]*"|'[^']*'))")),
                           QStringLiteral("-->")};
    static const Rules shell{QRegularExpression(QStringLiteral(
                                 R"((?<string>"(?:\\.|[^"\\])*"?|'[^']*'?)|(?<variable>\$(?:\{[^}]*\}?|[\w@#?*!$-]+))|(?<line>(?:^|(?<=\s))#.*))"
                                 R"(|(?<keyword>\b(?:if|then|else|elif|fi|for|while|until|do|done|case|esac|in|function|return|local|export|select|break|continue|exit)\b))")),
                             {}};
    static const Rules powerShell{
        QRegularExpression(QStringLiteral(
                               R"((?<block><#)|(?<line>#.*)|(?<string>"(?:`.|[^"`])*"?|'(?:''|[^'])*'?)|(?<variable>\$\{[^}]*\}?|\$[\w:?]+))"
                               R"(|(?<keyword>\b(?:if|else|elseif|foreach|for|while|do|until|switch|function|filter|param|return|try|catch|finally|throw|trap|begin|process|end|break|continue|exit|in|class|enum)\b))"
                               R"(|-(?:eq|ne|gt|ge|lt|le|like|notlike|match|notmatch|contains|notcontains|in|notin|replace|and|or|not|xor|is|isnot|as|f)\b)"
                               R"(|(?<command>\b[a-z]+-[a-z]\w*\b))"),
                           QRegularExpression::CaseInsensitiveOption),
        QStringLiteral("#>")};
    return language == Language::Xml ? xml : language == Language::Shell ? shell : powerShell;
}

} // namespace

QList<Span> spans(Language language, const QString& line, int& state)
{
    QList<Span> out;
    if (language == Language::Plain) return out;
    const Rules& r = rules(language);
    auto comment = [&](qsizetype from, qsizetype search) {
        const qsizetype end = line.indexOf(r.commentEnd, search);
        const qsizetype to = end < 0 ? line.size() : end + r.commentEnd.size();
        state = end < 0 ? InComment : None;
        out.append({int(from), int(to - from), Kind::Comment});
        return to;
    };
    qsizetype at = state == InComment ? comment(0, 0) : 0;
    while (state != InComment && at < line.size()) {
        const QRegularExpressionMatch m = r.token.match(line, at);
        if (!m.hasMatch()) break;
        auto has = [&m](const char* group) { return m.capturedStart(QLatin1String(group)) >= 0; };
        const qsizetype start = m.capturedStart();
        const Span span{int(start), int(m.capturedLength()), Kind::Keyword};
        qsizetype next = m.capturedEnd();
        if (has("block")) {
            next = comment(start, next);
        } else if (has("open")) {
            out.append({span.start, span.length, Kind::Tag});
            state = InTag;
        } else if (has("close")) {
            if (state == InTag) out.append({span.start, span.length, Kind::Tag}); // a ">" in text stays text
            state = None;
        } else if (has("attr") || has("value")) {
            if (state == InTag) out.append({span.start, span.length, has("attr") ? Kind::Attribute : Kind::Value});
        } else {
            out.append({span.start, span.length,
                        has("line")       ? Kind::Comment
                        : has("string")   ? Kind::Value
                        : has("variable") ? Kind::Variable
                        : has("command")  ? Kind::Command
                                          : Kind::Keyword});
        }
        at = std::max(next, start + 1);
    }
    return out;
}

} // namespace syntax
