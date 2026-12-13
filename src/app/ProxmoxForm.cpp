#include "app/ProxmoxForm.h"
#include "app/Icons.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFrame>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSpinBox>
#include <QStandardItemModel>
#include <QTreeView>
#include <QVBoxLayout>

#include <algorithm>

namespace proxmox::form {

namespace {
bool advancedShown = false; // as the web UI keeps it, for every window

QString tr(const char* text) { return QCoreApplication::translate("ProxmoxForm", text); }

void reset(QWidget* field)
{
    const QVariant was = field->property("was");
    if (!was.isValid()) return;
    if (auto* box = qobject_cast<QComboBox*>(field)) {
        const int i = box->findData(was.toString());
        if (i >= 0) box->setCurrentIndex(i);
        else box->setEditText(was.toString());
    } else if (auto* spin = qobject_cast<QSpinBox*>(field)) {
        spin->setValue(was.toInt());
    } else if (auto* real = qobject_cast<QDoubleSpinBox*>(field)) {
        real->setValue(was.toDouble());
    } else if (auto* button = qobject_cast<QAbstractButton*>(field)) {
        button->setChecked(was.toBool());
    } else if (auto* text = qobject_cast<QLineEdit*>(field)) {
        text->setText(was.toString());
    } else if (auto* lines = qobject_cast<QPlainTextEdit*>(field)) {
        lines->setPlainText(was.toString());
    }
}
} // namespace

Items items(std::initializer_list<std::pair<const char*, const char*>> list)
{
    Items out;
    for (const auto& [value, text] : list) out.append({QString::fromLatin1(value), QCoreApplication::translate("ProxmoxConfigDialog", text)});
    return out;
}

Window::Window(QWidget* parent, const QString& title) : QDialog(parent)
{
    setWindowTitle(title);
    auto* layout = new QVBoxLayout(this);
    more_ = new QWidget;
    auto* moreLayout = new QVBoxLayout(more_);
    moreLayout->setContentsMargins(0, 4, 0, 0);
    auto* rule = new QFrame;
    rule->setFrameShape(QFrame::HLine);
    rule->setFrameShadow(QFrame::Sunken);
    moreLayout->addWidget(rule);
    for (int advanced = 0; advanced < 2; ++advanced) {
        auto* columns = new QHBoxLayout;
        columns->setSpacing(24);
        for (int c = 0; c < 3; ++c) {
            auto* rows = rows_[advanced][c] = new QFormLayout;
            rows->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
            rows->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
            rows->setFormAlignment(Qt::AlignLeft | Qt::AlignTop);
            rows->setVerticalSpacing(8);
            if (c != Wide) columns->addLayout(rows, 1);
        }
        QBoxLayout* into = advanced ? moreLayout : layout;
        into->addLayout(columns);
        into->addLayout(rows_[advanced][Wide]);
    }
    layout->addWidget(more_);
}

void Window::add(Column column, const QString& label, QWidget* field, const QString& tip, bool advanced)
{
    if (label.isEmpty() && column != Wide) rows_[advanced][column]->addRow(new QLabel, field); // in the fields' column, as the others
    else rows_[advanced][column]->addRow(label, field);
    if (!tip.isEmpty()) {
        field->setToolTip(tip);
        if (QWidget* l = rows_[advanced][column]->labelForField(field)) l->setToolTip(tip);
    }
    hasAdvanced_ |= advanced;
    hasRight_ |= column == Right;
}

void Window::keepHidden(QWidget* field)
{
    field->setParent(this);
    field->hide();
}

bool Window::run()
{
    auto* resetButton = new QPushButton(icons::lucide("rotate-ccw"), tr("&Reset"));
    resetButton->setAutoDefault(false);
    connect(resetButton, &QPushButton::clicked, this, [this] {
        for (QWidget* field : findChildren<QWidget*>()) reset(field);
    });
    auto* advanced = new QCheckBox(tr("A&dvanced"));
    advanced->setLayoutDirection(Qt::RightToLeft); // its box after the text, as the web UI's
    advanced->setVisible(hasAdvanced_);
    advanced->setChecked(advancedShown);
    more_->setVisible(hasAdvanced_ && advancedShown);
    connect(advanced, &QCheckBox::toggled, this, [this](bool on) {
        advancedShown = on;
        more_->setVisible(on);
        layout()->activate();
        resize(width(), sizeHint().height());
    });
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    auto* footer = new QHBoxLayout;
    footer->addWidget(resetButton);
    footer->addStretch();
    footer->addWidget(advanced);
    footer->addSpacing(12);
    footer->addWidget(buttons);
    static_cast<QVBoxLayout*>(layout())->addLayout(footer);
    for (const int column : {Left, Right}) { // one label width above and below the Advanced line, as the web UI's
        QList<QWidget*> labels;
        for (const auto& level : rows_)
            for (QFormLayout* rows : {level[column], column == Left ? level[Wide] : nullptr})
                for (int r = 0; rows && r < rows->rowCount(); ++r)
                    if (QLayoutItem* item = rows->itemAt(r, QFormLayout::LabelRole); item && item->widget()) labels << item->widget();
        int width = 0;
        for (QWidget* label : labels) width = std::max(width, label->sizeHint().width());
        for (QWidget* label : labels) label->setMinimumWidth(width);
    }
    setMinimumWidth(hasRight_ ? 680 : 520);
    return exec() == QDialog::Accepted;
}

QComboBox* choice(const Items& list, const QString& current, bool editable)
{
    auto* box = new QComboBox;
    box->setEditable(editable);
    box->setInsertPolicy(QComboBox::NoInsert);
    box->setMaxVisibleItems(16);
    for (const auto& [value, text] : list) box->addItem(text, value);
    if (box->findData(current) < 0 && !(editable && current.isEmpty())) box->addItem(current.isEmpty() ? tr("Default") : current, current);
    box->setCurrentIndex(box->findData(current));
    box->setProperty("was", current);
    return box;
}

QComboBox* grid(const QStringList& headers, const std::vector<GridRow>& rows, const QString& current, bool editable)
{
    auto* box = new QComboBox;
    auto* model = new QStandardItemModel(0, int(headers.size()), box);
    model->setHorizontalHeaderLabels(headers);
    auto* view = new QTreeView;
    view->setRootIsDecorated(false);
    view->setUniformRowHeights(true);
    view->setAllColumnsShowFocus(true);
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->header()->setStretchLastSection(true);
    box->setModel(model);
    box->setView(view);
    box->setEditable(editable);
    box->setInsertPolicy(QComboBox::NoInsert);
    box->setMaxVisibleItems(14);
    box->setProperty("was", current);
    setRows(box, rows, current);
    return box;
}

void setRows(QComboBox* box, const std::vector<GridRow>& rows, const QString& current)
{
    auto* model = static_cast<QStandardItemModel*>(box->model());
    model->removeRows(0, model->rowCount());
    const int columns = model->columnCount();
    auto append = [model, columns](const QString& value, const QStringList& texts) {
        QList<QStandardItem*> cells;
        for (int c = 0; c < columns; ++c) {
            cells << new QStandardItem(texts.value(c));
            cells.last()->setEditable(false);
        }
        cells[0]->setData(value, Qt::UserRole);
        model->appendRow(cells);
    };
    for (const GridRow& r : rows) append(r.value, r.columns);
    if (box->findData(current) < 0 && !current.isEmpty()) append(current, {current}); // not listed: as it is
    box->setCurrentIndex(box->findData(current));
    auto* view = static_cast<QTreeView*>(box->view()); // as wide as its columns
    const QFontMetrics metrics(box->font());
    int width = 0;
    for (int c = 0; c < columns; ++c) {
        int w = metrics.horizontalAdvance(model->headerData(c, Qt::Horizontal).toString());
        for (int r = 0; r < model->rowCount(); ++r) w = std::max(w, metrics.horizontalAdvance(model->item(r, c)->text()));
        w = std::min(w + 28, 440);
        view->setColumnWidth(c, w);
        width += w;
    }
    view->setMinimumWidth(width + view->verticalScrollBar()->sizeHint().width() + 4);
}

QString picked(const QComboBox* box)
{
    const int i = box->currentIndex();
    if (box->isEditable() && (i < 0 || box->currentText() != box->itemText(i))) return box->currentText().trimmed();
    return box->currentData().toString();
}

QSpinBox* number(int min, int max, int value, const QString& special)
{
    auto* box = new QSpinBox;
    box->setRange(min, std::max(max, value));
    box->setValue(value);
    box->setSpecialValueText(special);
    box->setProperty("was", value);
    return box;
}

QCheckBox* check(const QString& text, bool on)
{
    auto* box = new QCheckBox(text);
    box->setChecked(on);
    box->setProperty("was", on);
    return box;
}

QLineEdit* line(const QString& text, const QString& placeholder)
{
    auto* box = new QLineEdit(text);
    box->setPlaceholderText(placeholder);
    box->setProperty("was", text);
    return box;
}

bool changed(const QWidget* field)
{
    const QVariant was = field->property("was");
    if (auto* box = qobject_cast<const QComboBox*>(field)) return picked(box) != was.toString();
    if (auto* spin = qobject_cast<const QSpinBox*>(field)) return spin->value() != was.toInt();
    if (auto* button = qobject_cast<const QAbstractButton*>(field)) return button->isChecked() != was.toBool();
    if (auto* text = qobject_cast<const QLineEdit*>(field)) return text->text().trimmed() != was.toString().trimmed();
    return false;
}

QString keep(const QComboBox* box, const QString& was) { return changed(box) ? picked(box) : was; }

QString keep(const QSpinBox* box, const QString& was)
{
    if (!changed(box)) return was;
    return !box->specialValueText().isEmpty() && box->value() == box->minimum() ? QString() : QString::number(box->value());
}

QString keep(const QCheckBox* box, const QString& was, const QString& on, const QString& off) { return !changed(box) ? was : box->isChecked() ? on : off; }

QString keep(const QLineEdit* box, const QString& was) { return changed(box) ? box->text().trimmed() : was; }

void put(Props& p, const QComboBox* box, const QString& name)
{
    if (changed(box)) setProp(p, name, picked(box));
}

void put(Props& p, const QCheckBox* box, const QString& name, const QString& on, const QString& off)
{
    if (changed(box)) setProp(p, name, box->isChecked() ? on : off);
}

void put(Props& p, const QSpinBox* box, const QString& name, int fallback)
{
    if (changed(box)) setProp(p, name, box->value() == fallback ? QString() : QString::number(box->value()));
}

void put(Props& p, const QLineEdit* box, const QString& name)
{
    if (changed(box)) setProp(p, name, box->text().trimmed());
}

QString head(const Props& p, const QString& name)
{
    const QString named = prop(p, name);
    return !named.isEmpty() || p.isEmpty() || !p.first().first.isEmpty() ? named : p.first().second;
}

void setHead(Props& p, const QString& name, const QString& value)
{
    auto i = std::find_if(p.begin(), p.end(), [&](const auto& item) { return item.first == name; });
    if (i == p.end() && !p.isEmpty() && p.first().first.isEmpty()) i = p.begin();
    if (i == p.end()) {
        if (!value.isEmpty()) p.prepend({QString(), value});
    } else if (value.isEmpty()) {
        p.erase(i);
    } else {
        i->second = value;
    }
}

void putHead(Props& p, const QComboBox* box, const QString& name)
{
    if (changed(box)) setHead(p, name, picked(box));
}

} // namespace proxmox::form
