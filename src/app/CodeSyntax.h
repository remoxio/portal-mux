#pragma once

#include <QList>
#include <QString>

// syntax colors for CodeEditor, line by line
namespace syntax {

enum class Language { Plain, Xml, Shell, PowerShell };
enum class Kind { Tag, Attribute, Value, Comment, Keyword, Variable, Command };

struct Span {
    int start, length;
    Kind kind;
};

// state carries an open comment or XML tag into the next line: 0 for the first
QList<Span> spans(Language language, const QString& line, int& state);

} // namespace syntax
