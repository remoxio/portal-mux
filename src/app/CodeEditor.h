#pragma once

#include "app/CodeSyntax.h"

#include <QPlainTextEdit>

class QPainter;
class CodeHighlighter;

// monospaced, unwrapped text with line numbers, syntax colors and a minimap
class CodeEditor : public QPlainTextEdit {
    Q_OBJECT
public:
    explicit CodeEditor(syntax::Language language, const QString& text = {}, QWidget* parent = nullptr);
    void setLanguage(syntax::Language language);

protected:
    void resizeEvent(QResizeEvent* event) override;
    void changeEvent(QEvent* event) override;

private:
    void placeMargins();
    void applyColors();
    void paintNumbers(QPainter& p, const QRect& r);
    void paintMap(QPainter& p, const QRect& r);
    double mapStep() const; // pixels per line
    QWidget* numbers_ = nullptr; // null until made: setFont in the constructor comes first
    QWidget* map_ = nullptr;
    CodeHighlighter* highlighter_;
};
