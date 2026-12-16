#include "app/CodeEditor.h"

#include <QAbstractTextDocumentLayout>
#include <QFontDatabase>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QSyntaxHighlighter>
#include <QTextBlock>

#include <array>
#include <functional>
#include <vector>

class CodeHighlighter : public QSyntaxHighlighter {
public:
    using QSyntaxHighlighter::QSyntaxHighlighter;
    syntax::Language language = syntax::Language::Plain;
    std::array<QTextCharFormat, 7> formats; // by syntax::Kind

protected:
    void highlightBlock(const QString& text) override
    {
        int state = std::max(0, previousBlockState());
        for (const syntax::Span& s : syntax::spans(language, text, state)) setFormat(s.start, s.length, formats[size_t(s.kind)]);
        setCurrentBlockState(state);
    }
};

namespace {

constexpr int MapWidth = 90;
constexpr double MapLine = 3; // a line's height in the minimap, less when the text is longer than it

class Margin : public QWidget {
public:
    Margin(QWidget* parent, std::function<void(QPainter&, const QRect&)> paint) : QWidget(parent), paint_(std::move(paint)) {}
    std::function<void(QMouseEvent*)> mouse;

protected:
    void paintEvent(QPaintEvent* e) override
    {
        QPainter p(this);
        paint_(p, e->rect());
    }
    void mousePressEvent(QMouseEvent* e) override
    {
        if (mouse) mouse(e);
    }
    void mouseMoveEvent(QMouseEvent* e) override
    {
        if (mouse && e->buttons() & Qt::LeftButton) mouse(e);
    }

private:
    std::function<void(QPainter&, const QRect&)> paint_;
};

QColor alpha(QColor c, int a)
{
    c.setAlpha(a);
    return c;
}

} // namespace

CodeEditor::CodeEditor(syntax::Language language, const QString& text, QWidget* parent)
    : QPlainTextEdit(parent), highlighter_(new CodeHighlighter(document()))
{
    setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    setLineWrapMode(NoWrap);
    auto* numbers = new Margin(this, [this](QPainter& p, const QRect& r) { paintNumbers(p, r); });
    auto* map = new Margin(this, [this](QPainter& p, const QRect& r) { paintMap(p, r); });
    map->mouse = [this](QMouseEvent* e) {
        QScrollBar* bar = verticalScrollBar();
        bar->setValue(int(e->position().y() / mapStep() - bar->pageStep() / 2.0));
    };
    numbers_ = numbers;
    map_ = map;
    auto repaint = [this] {
        numbers_->update();
        map_->update();
    };
    connect(this, &QPlainTextEdit::blockCountChanged, this, &CodeEditor::placeMargins);
    connect(this, &QPlainTextEdit::cursorPositionChanged, numbers_, qOverload<>(&QWidget::update));
    connect(verticalScrollBar(), &QScrollBar::valueChanged, this, repaint);
    connect(verticalScrollBar(), &QScrollBar::rangeChanged, this, repaint);
    connect(document()->documentLayout(), &QAbstractTextDocumentLayout::update, this, repaint); // text and its colors
    applyColors();
    highlighter_->language = language;
    setPlainText(text);
    placeMargins();
}

void CodeEditor::setLanguage(syntax::Language language)
{
    if (highlighter_->language == language) return;
    highlighter_->language = language;
    highlighter_->rehighlight();
}

void CodeEditor::applyColors()
{
    const bool dark = palette().color(QPalette::Base).lightness() < 128;
    // Tag, Attribute, Value, Comment, Keyword, Variable, Command
    static const char* const darkColors[] = {"#569cd6", "#9cdcfe", "#ce9178", "#6a9955", "#c586c0", "#4fc1ff", "#dcdcaa"};
    static const char* const lightColors[] = {"#800000", "#e50000", "#a31515", "#008000", "#af00db", "#001080", "#795e26"};
    for (size_t i = 0; i < highlighter_->formats.size(); ++i)
        highlighter_->formats[i].setForeground(QColor(QLatin1String(dark ? darkColors[i] : lightColors[i])));
    setTabStopDistance(fontMetrics().horizontalAdvance(QLatin1Char(' ')) * 4);
}

void CodeEditor::changeEvent(QEvent* event)
{
    QPlainTextEdit::changeEvent(event);
    if (event->type() == QEvent::PaletteChange || event->type() == QEvent::FontChange) {
        applyColors();
        highlighter_->rehighlight();
        placeMargins();
    }
}

void CodeEditor::placeMargins()
{
    if (!numbers_) return;
    const int digits = std::max(2, int(QString::number(blockCount()).size()));
    const int width = 12 + fontMetrics().horizontalAdvance(QLatin1Char('9')) * digits;
    setViewportMargins(width, 0, MapWidth, 0);
    const QRect v = viewport()->geometry();
    numbers_->setGeometry(v.left() - width, v.top(), width, v.height());
    map_->setGeometry(v.right() + 1, v.top(), MapWidth, v.height());
}

void CodeEditor::resizeEvent(QResizeEvent* event)
{
    QPlainTextEdit::resizeEvent(event);
    placeMargins();
}

void CodeEditor::paintNumbers(QPainter& p, const QRect& r)
{
    p.fillRect(r, palette().color(QPalette::Base));
    const QColor text = palette().color(QPalette::Text);
    const int current = textCursor().blockNumber();
    QTextBlock b = firstVisibleBlock();
    int top = qRound(blockBoundingGeometry(b).translated(contentOffset()).top());
    while (b.isValid() && top <= r.bottom()) {
        const int bottom = top + qRound(blockBoundingRect(b).height());
        if (b.isVisible() && bottom >= r.top()) {
            p.setPen(alpha(text, b.blockNumber() == current ? 220 : 100));
            p.drawText(QRect(0, top, numbers_->width() - 8, bottom - top), Qt::AlignRight | Qt::AlignVCenter, QString::number(b.blockNumber() + 1));
        }
        b = b.next();
        top = bottom;
    }
}

double CodeEditor::mapStep() const
{
    return std::min(MapLine, double(map_->height()) / std::max(1, blockCount())); // shortcut: a long text is squeezed to fit, not scrolled
}

void CodeEditor::paintMap(QPainter& p, const QRect& r)
{
    const QPalette pal = palette();
    p.fillRect(r, pal.color(QPalette::Base));
    p.setPen(alpha(pal.color(QPalette::Text), 30));
    p.drawLine(0, r.top(), 0, r.bottom());
    const double step = mapStep(), bar = step >= 2 ? step - 1 : step;
    const QColor plain = alpha(pal.color(QPalette::Text), 90);
    std::vector<QColor> colors;
    int row = 0;
    for (QTextBlock b = document()->firstBlock(); b.isValid(); b = b.next(), ++row) {
        const double y = row * step;
        if (y > r.bottom()) break;
        if (y + step < r.top()) continue;
        const QString t = b.text();
        const int n = std::min(int(t.size()), MapWidth - 6);
        colors.assign(size_t(n), plain);
        for (const QTextLayout::FormatRange& f : b.layout()->formats())
            for (int i = std::max(0, f.start); i < std::min(n, f.start + f.length); ++i) colors[size_t(i)] = alpha(f.format.foreground().color(), 210);
        for (int i = 0; i < n;) {
            if (t[i].isSpace()) {
                ++i;
                continue;
            }
            int j = i;
            while (j < n && !t[j].isSpace() && colors[size_t(j)] == colors[size_t(i)]) ++j;
            p.fillRect(QRectF(4 + i, y, j - i, bar), colors[size_t(i)]);
            i = j;
        }
    }
    const QScrollBar* scroll = verticalScrollBar();
    if (scroll->maximum() > 0)
        p.fillRect(QRectF(1, scroll->value() * step, MapWidth - 1, std::max(6.0, scroll->pageStep() * step)), alpha(pal.color(QPalette::Highlight), 45));
}
