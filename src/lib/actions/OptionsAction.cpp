// SPDX-License-Identifier: LGPL-3.0-or-later 
// A corresponding LICENSE file is located in the root directory of this source tree 
// Copyright (C) 2023 BioVault (Biomedical Visual Analytics Unit LUMC - TU Delft) 

#include "OptionsAction.h"
#include "ModelSelectionAction.h"

#include "util/Miscellaneous.h"
#include "util/Serialization.h"

#include "widgets/FileDialog.h"

#include <QCheckBox>
#include <QDebug>
#include <QGraphicsOpacityEffect>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMouseEvent>
#include <QResizeEvent>
#include <QSignalBlocker>
#include <QTimer>
#include <QToolButton>

#include <utility>

using namespace mv::util;

namespace mv::gui {

OptionsAction::OptionsAction(QObject* parent, const QString& title, const QStringList& options /*= QStringList()*/, const QStringList& selectedOptions /*= QStringList()*/) :
    WidgetAction(parent, title),
    _optionsModel({}),
    _fileAction(*this),
    _serializeAllOptions(false)
{
    setText(title);
    setDefaultWidgetFlags(WidgetFlag::Default);
    initialize(options, selectedOptions);

    connect(&_optionsModel, &QAbstractItemModel::dataChanged, this, [this](const QModelIndex&, const QModelIndex&, const QList<int>& roles) -> void {
        if (!roles.isEmpty() && !roles.contains(Qt::CheckStateRole))
            return;

        saveToSettings();
        emit selectedOptionsChanged(getSelectedOptions());
    });
}

void OptionsAction::initialize(const QStringList& options /*= QStringList()*/, const QStringList& selectedOptions /*= QStringList()*/)
{
    setOptions(options);
    setSelectedOptions(selectedOptions);
}

QStringList OptionsAction::getOptions() const
{
    return _optionsModel.stringList();
}

const CheckableStringListModel& OptionsAction::getOptionsModel() const
{
    return _optionsModel;
}

CheckableStringListModel& OptionsAction::getOptionsModel()
{
    return _optionsModel;
}

std::uint32_t OptionsAction::getNumberOfOptions() const
{
    return _optionsModel.rowCount();
}

bool OptionsAction::hasOption(const QString& option) const
{
    return _optionsModel.match(_optionsModel.index(0, 0), Qt::DisplayRole, option).count() >= 1;
}

bool OptionsAction::hasOptions() const
{
    return _optionsModel.rowCount() >= 1;
}

void OptionsAction::setOptions(const QStringList& options, bool clearSelection /*= false*/)
{
    _optionsModel.setStrings(options);

    for (auto callback = _optionConfigurationCallbacks.begin(); callback != _optionConfigurationCallbacks.end();)
    {
        if (!options.contains(callback.key()))
            callback = _optionConfigurationCallbacks.erase(callback);
        else
            ++callback;
    }

    if (clearSelection)
        _optionsModel.setCheckedIndicesFromStrings({});

    emit optionsChanged(getOptions());
}

QStringList OptionsAction::getSelectedOptions() const
{
    return _optionsModel.getCheckedStrings();
}

QList<std::int32_t> OptionsAction::getSelectedOptionIndices() const
{
    return _optionsModel.getCheckedIndicesList();
}

bool OptionsAction::isOptionSelected(const QString& option) const
{
    const auto matches = _optionsModel.match(_optionsModel.index(0, 0), Qt::DisplayRole, option, -1, Qt::MatchExactly);

    if (matches.isEmpty())
        return false;

    return matches.first().data(Qt::CheckStateRole).toInt() == Qt::Checked;
}

void OptionsAction::setOptionEnabled(const QString& option, const bool enabled)
{
    if (!hasOption(option) || isOptionEnabled(option) == enabled)
        return;

    _optionsModel.setStringEnabled(option, enabled);
    emit optionEnabledChanged(option, enabled);
}

bool OptionsAction::isOptionEnabled(const QString& option) const
{
    return _optionsModel.isStringEnabled(option);
}

bool OptionsAction::hasSelectedOptions() const
{
    for (std::int32_t optionIndex = 0; optionIndex < _optionsModel.rowCount(); optionIndex++)
        if (_optionsModel.index(optionIndex, 0).data(Qt::CheckStateRole).toInt() == Qt::Checked)
            return true;

    return false;
}

void OptionsAction::selectOption(const QString& option, bool unselect /*= false*/)
{
    if (!unselect && !isOptionEnabled(option))
        return;

    const auto matches = _optionsModel.match(_optionsModel.index(0, 0), Qt::DisplayRole, option, 1, Qt::MatchExactly);

    if (!matches.isEmpty())
        _optionsModel.setData(matches.first(), unselect ? Qt::Unchecked : Qt::Checked, Qt::CheckStateRole);

    saveToSettings();
}

void OptionsAction::toggleOption(const QString& option)
{
    //if (!hasOption(option))
    //    return;

    selectOption(option, isOptionSelected(option));
}

void OptionsAction::setSelectedOptions(const QStringList& selectedOptions)
{
    if (selectedOptions == getSelectedOptions())
        return;

    auto previousSelectedOptions = getSelectedOptions();

    _optionsModel.setCheckedIndicesFromStrings(selectedOptions);

    if (getSelectedOptions() != previousSelectedOptions)
        emit selectedOptionsChanged(getSelectedOptions());

    saveToSettings();
}

void OptionsAction::setSelectedOptions(const CheckableStringListModel::CheckedIndicesSet& selectedOptions) 
{
    if (selectedOptions == _optionsModel.getCheckedIndicesSet())
        return;

    _optionsModel.setCheckedIndicesSet(selectedOptions);

    saveToSettings();
}

void OptionsAction::setOptionToolTips(const QMap<QString, QString>& toolTips)
{
    _optionToolTips = toolTips;

    emit optionToolTipsChanged();
}

QString OptionsAction::getOptionToolTip(const QString& option) const
{
    return _optionToolTips.value(option);
}

void OptionsAction::setOptionConfigurationCallback(const QString& option, std::function<void()> callback)
{
    if (!hasOption(option))
        return;

    if (callback)
        _optionConfigurationCallbacks.insert(option, std::move(callback));
    else
        _optionConfigurationCallbacks.remove(option);

    emit optionConfigurationChanged();
}

bool OptionsAction::hasOptionConfigurationCallback(const QString& option) const
{
    return _optionConfigurationCallbacks.contains(option) && static_cast<bool>(_optionConfigurationCallbacks.value(option));
}

void OptionsAction::configureOption(const QString& option) const
{
    const auto callback = _optionConfigurationCallbacks.value(option);
    if (callback)
        callback();
}

void OptionsAction::selectAll()
{
    setSelectedOptions(getOptions());
}

void OptionsAction::selectNone()
{
    setSelectedOptions(QStringList{});
}

void OptionsAction::selectInvert()
{
    _optionsModel.invertChecks();
}

void OptionsAction::connectToPublicAction(WidgetAction* publicAction, bool recursive /*= true*/)
{
    auto publicOptionsAction = dynamic_cast<OptionsAction*>(publicAction);

    Q_ASSERT(publicOptionsAction != nullptr);

    if (publicOptionsAction == nullptr)
        return;

    const auto updatePublicOptions = [this, publicOptionsAction]() -> void {
        auto allOptions = publicOptionsAction->getOptions() + getOptions();

        allOptions.removeDuplicates();
        allOptions.sort();

        publicOptionsAction->setOptions(allOptions);
    };

    updatePublicOptions();

    const auto initializeSelectedOptions = [this, publicOptionsAction]() -> void {
        auto publicSelectedOptions = publicOptionsAction->getSelectedOptions();

        for (auto selectedOption : getSelectedOptions())
            publicSelectedOptions << selectedOption;

        setSelectedOptions(publicSelectedOptions);
    };

    initializeSelectedOptions();

    const auto initializePublicOptionsSelection = [this, publicOptionsAction]() -> void {
        auto publicSelectedOptions = publicOptionsAction->getSelectedOptions();

        for (auto selectedOption : getSelectedOptions())
            publicSelectedOptions << selectedOption;

        publicOptionsAction->setSelectedOptions(publicSelectedOptions);
    };

    initializePublicOptionsSelection();

    connect(this, &OptionsAction::selectedOptionsChanged, this, [this, publicOptionsAction]() -> void {
        auto publicSelectedOptions = publicOptionsAction->getSelectedOptions();

        for (auto option : getOptions())
            publicSelectedOptions.removeOne(option);

        for (auto selectedOption : getSelectedOptions())
            publicSelectedOptions << selectedOption;

        publicOptionsAction->setSelectedOptions(publicSelectedOptions);
    });

    connect(publicOptionsAction, &OptionsAction::selectedOptionsChanged, this, [this](const QStringList& selectedOptions) -> void {
        setSelectedOptions(selectedOptions);
    });

    connect(this, &OptionsAction::optionsChanged, this, updatePublicOptions);

    WidgetAction::connectToPublicAction(publicAction, recursive);
}

void OptionsAction::disconnectFromPublicAction(bool recursive)
{
    if (!isConnected())
        return;

    auto publicOptionsAction = dynamic_cast<OptionsAction*>(getPublicAction());

    Q_ASSERT(publicOptionsAction != nullptr);

    if (publicOptionsAction == nullptr)
        return;

    disconnect(this, &OptionsAction::selectedOptionsChanged, this, nullptr);
    disconnect(publicOptionsAction, &OptionsAction::selectedOptionsChanged, this, nullptr);
    disconnect(this, &OptionsAction::optionsChanged, this, nullptr);

    WidgetAction::disconnectFromPublicAction(recursive);
}

void OptionsAction::setSerializeAllOptions(bool serializeAllOptions)
{
    _serializeAllOptions = serializeAllOptions;
}

bool OptionsAction::getSerializeAllOptions() const
{
    return _serializeAllOptions;
}

void OptionsAction::fromVariantMap(const QVariantMap& variantMap)
{
    WidgetAction::fromVariantMap(variantMap);

    variantMapMustContain(variantMap, "Value");
    variantMapMustContain(variantMap, "IsPublic");

    bool serializeAllOptions = false;

    if (variantMap.contains("SerializeAllOptions")) { // backwards compatible with projects saved with core version <= 1.3
        setSerializeAllOptions(variantMap["SerializeAllOptions"].toBool());
        serializeAllOptions = getSerializeAllOptions();
    }

    if (variantMap["IsPublic"].toBool() || serializeAllOptions)
        setOptions(variantMap["Options"].toStringList());

    setSelectedOptions(variantMap["Value"].toStringList());
}

QVariantMap OptionsAction::toVariantMap() const
{
    auto variantMap = WidgetAction::toVariantMap();

    variantMap.insert({
        { "SerializeAllOptions", getSerializeAllOptions() }
    });

    variantMap.insert({
        { "Value", getSelectedOptions() }
    });

    if (isPublic() || getSerializeAllOptions()) {
        variantMap.insert({
            { "Options", getOptions() }
        });
    }

    return variantMap;
}

OptionsAction::ComboBoxWidget::ComboBoxWidget(QWidget* parent, OptionsAction* optionsAction, const std::int32_t& widgetFlags) :
    QWidget(parent),
    _optionsAction(optionsAction),
    _preventPopupClose(false)
{
    auto comboBoxCheckableTableView = new CheckableTableView(this);

    _comboBox.setObjectName("ComboBox");
    _comboBox.setEditable(true);
    _comboBox.setCompleter(&_completer);
    _comboBox.setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    _comboBox.setSizeAdjustPolicy(optionsAction->getOptionsModel().rowCount() > 1000 ? QComboBox::AdjustToMinimumContentsLengthWithIcon : QComboBox::AdjustToContents);
    _comboBox.setView(comboBoxCheckableTableView);
    _comboBox.setModel(&optionsAction->getOptionsModel());

    _completer.setCaseSensitivity(Qt::CaseInsensitive);
    _completer.setFilterMode(Qt::MatchContains);
    _completer.setPopup(new CheckableTableView(this));

    connect(optionsAction, &OptionsAction::selectedOptionsChanged, this, &ComboBoxWidget::updateCurrentText);
    connect(&_comboBox, &QComboBox::activated, this, &ComboBoxWidget::updateCurrentText);
    connect(&_completer, QOverload<const QString&>::of(&QCompleter::activated), this, &ComboBoxWidget::updateCurrentText);
    connect(&_completer, QOverload<const QModelIndex&>::of(&QCompleter::activated), this, &ComboBoxWidget::updateCurrentText);

    updateCurrentText();

    _comboBox.installEventFilter(this);
    _comboBox.lineEdit()->installEventFilter(this);

    _comboBox.init();

    _layout.setContentsMargins(0, 0, 0, 0);

    _layout.addWidget(&_comboBox);

    if (widgetFlags & WidgetFlag::Selection) {
        auto modelSelectionAction = new ModelSelectionAction(this, "Selection", comboBoxCheckableTableView->selectionModel());

        _layout.addWidget(modelSelectionAction->createCollapsedWidget(this));

        connect(&modelSelectionAction->getSelectAllAction(), &TriggerAction::triggered, this, [this]() -> void {
            _optionsAction->setSelectedOptions(_optionsAction->getOptions());
        });

        connect(&modelSelectionAction->getClearSelectionAction(), &TriggerAction::triggered, this, [this]() -> void {
            _optionsAction->setSelectedOptions(QStringList());
        });

        connect(&modelSelectionAction->getInvertSelectionAction(), &TriggerAction::triggered, this, [this]() -> void {
            auto invertedSelectedOptions = _optionsAction->getOptions();

            for (const auto& selectedOption : _optionsAction->getSelectedOptions())
                invertedSelectedOptions.removeOne(selectedOption);

            _optionsAction->setSelectedOptions(invertedSelectedOptions);
        });
    }

    if (widgetFlags & WidgetFlag::File)
        _layout.addWidget(_optionsAction->getFileAction().createCollapsedWidget(this));

    setLayout(&_layout);
}

void OptionsAction::ComboBoxWidget::updateCurrentText() const
{
    const auto selectedOptions = _optionsAction->getSelectedOptions();

    QString text;

    if (selectedOptions.isEmpty())
        text = "None selected";
    else {
        if (selectedOptions.count() > 100)
            text = QString("%1 selected").arg(QString::number(selectedOptions.count()));
        else
            text = _optionsAction->getSelectedOptions().join(", ");
    }

    QFontMetrics metrics(_comboBox.lineEdit()->font());

    _comboBox.lineEdit()->setText(metrics.elidedText(text, Qt::ElideMiddle, _comboBox.lineEdit()->width()));
};

bool OptionsAction::ComboBoxWidget::eventFilter(QObject* target, QEvent* event)
{
    switch (event->type())
    {
        case QEvent::MouseButtonPress:
        {
            if (target == _comboBox.lineEdit())
                QTimer::singleShot(0, _comboBox.lineEdit(), &QLineEdit::selectAll);

            break;
        }

        case QEvent::Resize:
        {
            if (target == _comboBox.lineEdit())
                updateCurrentText();

            break;
        }

        case QEvent::FocusOut:
        {
            if (target == this)
                updateCurrentText();

            break;
        }

        default:
            break;
    }

    return QWidget::eventFilter(target, event);
}

OptionsAction::ListViewWidget::ListViewWidget(QWidget* parent, OptionsAction* optionsAction, const std::int32_t& widgetFlags) :
    QWidget(parent),
    _optionsAction(optionsAction),
    _tableAction(this, "Options")
{
    _tableAction.initialize(&optionsAction->getOptionsModel(), &_filterModel, "Option");
    _tableAction.setIconByName("list-check");
    _tableAction.getShowHeaderSettingsAction().setChecked(false);
    _tableAction.getModelFilterAction().setVisible(widgetFlags & WidgetFlag::Filter);
    _tableAction.getModelSelectionAction().setVisible(widgetFlags & WidgetFlag::Selection);
    _tableAction.getToolbarGroupAction().setVisible(widgetFlags & (WidgetFlag::Filter | WidgetFlag::Selection | WidgetFlag::File));
    if (widgetFlags & WidgetFlag::File)
        _tableAction.getToolbarGroupAction().addAction(&optionsAction->getFileAction());

    _tableAction.setWidgetConfigurationFunction([this](WidgetAction* action, QWidget* widget) -> void {
        auto tableView = widget->findChild<QTableView*>("TableView");

        Q_ASSERT(tableView != nullptr);

        if (tableView == nullptr)
            return;

        tableView->setWindowIcon(_optionsAction->icon());

        CheckableTableView::configure(tableView);
        
        tableView->setAlternatingRowColors(true);

        auto horizontalHeader   = tableView->horizontalHeader();
        auto verticalHeader     = tableView->verticalHeader();

        horizontalHeader->setVisible(false);
        horizontalHeader->setStretchLastSection(true);

        verticalHeader->setVisible(false);
        verticalHeader->setDefaultSectionSize(verticalHeader->fontMetrics().height());
    });

    auto layout = new QVBoxLayout();

    layout->setContentsMargins(0, 0, 0, 0);

    layout->addWidget(_tableAction.createWidget(this));

    setLayout(layout);

    auto& modelFilterAction = _tableAction.getModelFilterAction();

    modelFilterAction.getFilterGroupAction().setShowLabels(false);
    modelFilterAction.getFilterColumnAction().setVisible(false);

    auto& modelSelectionAction = _tableAction.getModelSelectionAction();

    connect(&modelSelectionAction.getSelectAllAction(), &TriggerAction::triggered, this, [this]() -> void {
        _optionsAction->setSelectedOptions(_optionsAction->getOptions());
    });

    connect(&modelSelectionAction.getClearSelectionAction(), &TriggerAction::triggered, this, [this]() -> void {
        _optionsAction->setSelectedOptions(QStringList());
    });

    connect(&modelSelectionAction.getInvertSelectionAction(), &TriggerAction::triggered, this, [this]() -> void {
        auto invertedSelectedOptions = _optionsAction->getOptions();

        for (const auto& selectedOption : _optionsAction->getSelectedOptions())
            invertedSelectedOptions.removeOne(selectedOption);

        _optionsAction->setSelectedOptions(invertedSelectedOptions);
    });
}

OptionsAction::TagsViewWidget::TagsViewWidget(QWidget* parent, OptionsAction* optionsAction, const std::int32_t& widgetFlags) :
    QWidget(parent),
    _optionsAction(optionsAction),
    _hasSelectionTags(widgetFlags & OptionsAction::Selection)
{
    setLayout(&_flowLayout);

    _flowLayout.setContentsMargins(0, 0, 0, 0);

    connect(_optionsAction, &OptionsAction::optionsChanged, this, &TagsViewWidget::updateFlowLayout);
    connect(_optionsAction, &OptionsAction::optionToolTipsChanged, this, &TagsViewWidget::updateFlowLayout);
    connect(_optionsAction, &OptionsAction::optionConfigurationChanged, this, &TagsViewWidget::updateFlowLayout);

    updateFlowLayout();
}

OptionsAction::CheckboxesViewWidget::CheckboxesViewWidget(QWidget* parent, OptionsAction* optionsAction, QBoxLayout::Direction orientation) :
    QWidget(parent),
    _optionsAction(optionsAction),
    _layout(orientation)
{
    _layout.setContentsMargins(0, 0, 0, 0);
    setLayout(&_layout);

    connect(_optionsAction, &OptionsAction::optionsChanged, this, &CheckboxesViewWidget::updateCheckboxes);
    connect(_optionsAction, &OptionsAction::selectedOptionsChanged, this, &CheckboxesViewWidget::updateSelection);
    connect(_optionsAction, &OptionsAction::optionToolTipsChanged, this, &CheckboxesViewWidget::updateCheckboxes);
    connect(_optionsAction, &OptionsAction::optionEnabledChanged, this, [this](const QString&, const bool) { updateCheckboxes(); });

    updateCheckboxes();
}

void OptionsAction::CheckboxesViewWidget::updateCheckboxes()
{
    QLayoutItem* layoutItem = nullptr;

    while ((layoutItem = _layout.takeAt(0)) != nullptr) {
        delete layoutItem->widget();
        delete layoutItem;
    }

    _checkboxes.clear();

    for (const auto& option : _optionsAction->getOptions()) {
        auto checkBox = new QCheckBox(option, this);
        checkBox->setEnabled(_optionsAction->isOptionEnabled(option));
        const auto optionToolTip = _optionsAction->getOptionToolTip(option);

        if (!optionToolTip.isEmpty())
            checkBox->setToolTip(optionToolTip);

        connect(checkBox, &QCheckBox::toggled, this, [this, option](bool checked) {
            _optionsAction->selectOption(option, !checked);
        });

        _checkboxes.insert(option, checkBox);
        _layout.addWidget(checkBox);
    }

    updateSelection();
}

void OptionsAction::CheckboxesViewWidget::updateSelection()
{
    for (auto checkboxIterator = _checkboxes.cbegin(); checkboxIterator != _checkboxes.cend(); ++checkboxIterator) {
        const QSignalBlocker signalBlocker(checkboxIterator.value());
        checkboxIterator.value()->setChecked(_optionsAction->isOptionSelected(checkboxIterator.key()));
    }
}

void OptionsAction::TagsViewWidget::updateFlowLayout()
{
    _widgetsMap.clear();

    QLayoutItem* layoutItem = nullptr;

    while ((layoutItem = _flowLayout.takeAt(0)) != nullptr) {
        delete layoutItem->widget();
        delete layoutItem;
    }

    for (const auto& option : _optionsAction->getOptions())
        addOption(option, TagLabel::Type::Regular, this);

    if (_hasSelectionTags) {
        addOption("All", TagLabel::Type::SelectAll, this);
        addOption("None", TagLabel::Type::SelectNone, this);
        addOption("Invert", TagLabel::Type::SelectInvert, this);
    }
}

OptionsAction::TagsViewWidget::TagLabel* OptionsAction::TagsViewWidget::addOption(const QString& option, const TagLabel::Type& type, QWidget* parent /*= nullptr*/)
{
    auto tagLabel = new TagLabel(option, type, _optionsAction, parent);

    _widgetsMap[option] = tagLabel;

    _flowLayout.addWidget(tagLabel);

    return tagLabel;
}

OptionsAction::TagsViewWidget::TagLabel::TagLabel(const QString& option, const Type& type, OptionsAction* optionsAction, QWidget* parent /*= nullptr*/) :
    QLabel(option, parent),
    _type(type),
    _option(option),
    _optionsAction(optionsAction)
{
    setObjectName("Tag");

    if (_type == Type::Regular && _optionsAction->hasOptionConfigurationCallback(_option)) {
        _configurationButton = new QToolButton(this);

        _configurationButton->setObjectName("OptionConfigurationButton");
        _configurationButton->setToolTip(tr("Configure %1").arg(_option));
        _configurationButton->setAutoRaise(true);
        _configurationButton->setCursor(Qt::PointingHandCursor);
        _configurationButton->setFocusPolicy(Qt::StrongFocus);
        _configurationButton->setStyleSheet("QToolButton { background: transparent; border: none; padding: 0 2px; }");
        auto* opacityEffect = new QGraphicsOpacityEffect(_configurationButton);
        _configurationButton->setGraphicsEffect(opacityEffect);
        _configurationButton->installEventFilter(this);
        TriggerAction configurationIcon(this, tr("Configure %1").arg(_option));
        configurationIcon.setIconByName("gear");
        _configurationButton->setIcon(configurationIcon.icon());
        _configurationButton->setIconSize(QSize(10, 10));
        setContentsMargins(0, 0, _configurationButton->sizeHint().width(), 0);
        connect(_configurationButton, &QToolButton::clicked, this, [this] {
            if (_optionsAction->isOptionSelected(_option))
                _optionsAction->configureOption(_option);
        });
    }

    connect(_optionsAction, &OptionsAction::selectedOptionsChanged, this, &TagLabel::updateStyle);
    connect(_optionsAction, &OptionsAction::optionEnabledChanged, this, [this](const QString& option, const bool) {
        if (option == _option)
            updateStyle();
    });
    connect(&_optionsAction->getOptionsModel(), &QAbstractItemModel::dataChanged, this, [this](const QModelIndex&, const QModelIndex&, const QList<int>&) {
        QTimer::singleShot(0, this, &TagLabel::updateStyle);
    });

    updateStyle();
}

void OptionsAction::TagsViewWidget::TagLabel::mousePressEvent(QMouseEvent* event)
{
    QLabel::mousePressEvent(event);

    if (event->button() != Qt::LeftButton)
        return;

    switch (_type)
    {
        case Type::Regular:
            if (_optionsAction->isOptionEnabled(_option))
                _optionsAction->toggleOption(_option);
            break;

        case Type::SelectAll:
            _optionsAction->selectAll();
            break;

        case Type::SelectNone:
            _optionsAction->selectNone();
            break;

        case Type::SelectInvert:
            _optionsAction->selectInvert();
            break;
    }
}

void OptionsAction::TagsViewWidget::TagLabel::resizeEvent(QResizeEvent* resizeEvent)
{
    QLabel::resizeEvent(resizeEvent);

    if (_configurationButton)
        _configurationButton->setGeometry(width() - _configurationButton->sizeHint().width() - 3, 1, _configurationButton->sizeHint().width(), height() - 2);
}

void OptionsAction::TagsViewWidget::TagLabel::enterEvent(QEnterEvent* enterEvent)
{
    QLabel::enterEvent(enterEvent);

    updateStyle();
}

void OptionsAction::TagsViewWidget::TagLabel::leaveEvent(QEvent* leaveEvent)
{
    QLabel::leaveEvent(leaveEvent);

    QTimer::singleShot(0, this, &TagLabel::updateStyle);
}

bool OptionsAction::TagsViewWidget::TagLabel::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == _configurationButton && (event->type() == QEvent::Enter || event->type() == QEvent::Leave || event->type() == QEvent::FocusIn || event->type() == QEvent::FocusOut))
        QTimer::singleShot(0, this, &TagLabel::updateStyle);

    return QLabel::eventFilter(watched, event);
}

void OptionsAction::TagsViewWidget::TagLabel::updateStyle()
{
    const auto isOptionSelected = _optionsAction->isOptionSelected(_option);
    const auto isOptionEnabled = _type != Type::Regular || _optionsAction->isOptionEnabled(_option);

    setEnabled(isOptionEnabled);
    setCursor(isOptionEnabled && _type == Type::Regular ? Qt::PointingHandCursor : Qt::ArrowCursor);

    if (_type == Type::Regular)
    {
        const auto widgetPalette = palette();
        const auto isHovered = isOptionEnabled && (underMouse() || (_configurationButton && _configurationButton->underMouse()));
        const auto paletteGroup = isOptionEnabled ? QPalette::Active : QPalette::Disabled;
        const auto unselectedColor = widgetPalette.color(paletteGroup, QPalette::Midlight);
        auto backgroundColor = isOptionSelected ? widgetPalette.color(QPalette::Highlight) : unselectedColor;
        if (isOptionSelected && isHovered)
            backgroundColor = backgroundColor.lighter(115);

        const auto textColor = widgetPalette.color(paletteGroup, isOptionSelected ? QPalette::HighlightedText : QPalette::ButtonText);
        const auto borderColor = isOptionSelected || isHovered ? widgetPalette.color(paletteGroup, QPalette::Highlight) : widgetPalette.color(paletteGroup, QPalette::Mid);

        const auto selectionToolTip = isOptionEnabled ?
            QString("%1 %2 selected, click to toggle").arg(_option, isOptionSelected ? "is" : "is not") :
            QString("%1 is unavailable").arg(_option);
        const auto optionToolTip = _optionsAction->getOptionToolTip(_option);
        setToolTip(optionToolTip.isEmpty() ? selectionToolTip : QString("%1\n%2").arg(selectionToolTip, optionToolTip));
        if (_configurationButton)
        {
            const auto isGearHovered = _configurationButton->underMouse() || _configurationButton->hasFocus();
            _configurationButton->setEnabled(isOptionEnabled && isOptionSelected);
            if (auto* opacityEffect = qobject_cast<QGraphicsOpacityEffect*>(_configurationButton->graphicsEffect()))
                opacityEffect->setOpacity(isOptionEnabled && isOptionSelected ? (isGearHovered ? 1.0 : isHovered ? 0.72 : 0.32) : isHovered ? 0.28 : 0.20);
        }
        setStyleSheet(QStringLiteral("QLabel#Tag { background-color: %1; color: %2; font-size: 90%; font-weight: normal; border: 1px solid %3; border-radius: 5px; padding: 2px 5px; }")
            .arg(getColorAsCssString(backgroundColor), getColorAsCssString(textColor), getColorAsCssString(borderColor)));
        return;
    }

    QColor textColor;

    switch (_type)
    {
        case Type::Regular:
            setToolTip(QString("%1 %2 selected, click to toggle").arg(_option, isOptionSelected ? "is" : "is not"));
            break;

        case Type::SelectAll:
            textColor = _optionsAction->getOptions().count() != _optionsAction->getSelectedOptions().count() ? Qt::black : Qt::gray;
            setToolTip("Click to select all options");
            break;

        case Type::SelectNone:
            textColor = !_optionsAction->getOptions().isEmpty() && !_optionsAction->getSelectedOptions().isEmpty() ? Qt::black : Qt::gray;
            setToolTip("Click to clear the options selection");
            break;

        case Type::SelectInvert:
            setToolTip("Click to invert the options selection");
            break;
    }

    setStyleSheet(QStringLiteral("QLabel#Tag { background-color: %1; color: %2; font-weight: %3; border-radius: 5px; padding: 3px; }")
        .arg(isOptionSelected ? (underMouse() ? "rgb(160, 160, 160)" : "rgb(150, 150, 150)") : (underMouse() ? "rgb(220, 220, 220)" : "rgb(210, 210, 210)"), getColorAsCssString(textColor), _type == Type::Regular ? "normal" : "bold"));
}

QWidget* OptionsAction::getWidget(QWidget* parent, const std::int32_t& widgetFlags)
{
    auto widget     = new WidgetActionWidget(parent, this, widgetFlags);
    auto layout     = new QHBoxLayout();

    if (!widget->isPopup())
        layout->setContentsMargins(0, 0, 0, 0);

    if (widgetFlags & WidgetFlag::ComboBox)
        layout->addWidget(new OptionsAction::ComboBoxWidget(parent, this, widgetFlags));

    if (widgetFlags & WidgetFlag::ListView)
        layout->addWidget(new OptionsAction::ListViewWidget(parent, this, widgetFlags));

    if (widgetFlags & WidgetFlag::Tags)
        layout->addWidget(new OptionsAction::TagsViewWidget(parent, this, widgetFlags));

    if (widgetFlags & WidgetFlag::VerticalCheckboxes)
        layout->addWidget(new OptionsAction::CheckboxesViewWidget(parent, this, QBoxLayout::TopToBottom));
    else if (widgetFlags & WidgetFlag::HorizontalCheckboxes)
        layout->addWidget(new OptionsAction::CheckboxesViewWidget(parent, this, QBoxLayout::LeftToRight));

    widget->setLayout(layout);

    return widget;
}

OptionsAction::FileAction::FileAction(OptionsAction& optionsAction) :
    HorizontalGroupAction(&optionsAction, "File"),
    _optionsAction(optionsAction),
    _loadSelectionAction(this, "Load selection"),
    _saveSelectionAction(this, "Save selection")
{
    setText("File");
    setToolTip("Load/save selection");
    setIconByName("file");
    setConfigurationFlag(WidgetAction::ConfigurationFlag::ForceCollapsedInGroup);

    addAction(&_loadSelectionAction);
    addAction(&_saveSelectionAction);

    _loadSelectionAction.setDefaultWidgetFlags(TriggerAction::Icon);
    _saveSelectionAction.setDefaultWidgetFlags(TriggerAction::Icon);

    _loadSelectionAction.setIconByName("file-import");
    _saveSelectionAction.setIconByName("file-export");

    const auto updateReadOnly = [this]() -> void {
        _loadSelectionAction.setEnabled(_optionsAction.getOptions().count() >= 1);
        _saveSelectionAction.setEnabled(_optionsAction.getOptions().count() >= 1);
    };

    connect(&_optionsAction, &OptionsAction::selectedOptionsChanged, this, updateReadOnly);

    connect(&_loadSelectionAction, &TriggerAction::triggered, this, [this]() -> void {
        FileOpenDialog fileOpenDialog;

        fileOpenDialog.setWindowTitle("Open selection from file");
        fileOpenDialog.setNameFilters({ "Selection files (*.json)" });
        fileOpenDialog.setDefaultSuffix(".json");

        connect(&fileOpenDialog, &QFileDialog::accepted, this, [this, &fileOpenDialog]() -> void {
            if (fileOpenDialog.selectedFiles().count() != 1)
                throw std::runtime_error("Only one file may be selected");

            QFile jsonFile(fileOpenDialog.selectedFiles().first());

            if (jsonFile.open(QFile::ReadOnly)) {
                const auto jsonDocument = QJsonDocument::fromJson(jsonFile.readAll());
                const auto variantMap = jsonDocument.toVariant().toMap();
                const auto selection = variantMap["selection"].toStringList();

                _optionsAction.setSelectedOptions(selection);

                _loadSelectionAction.setEnabled(false);
            }
        });

        fileOpenDialog.exec();
    });

    connect(&_saveSelectionAction, &TriggerAction::triggered, this, [this]() -> void {
        FileSaveDialog fileSaveDialog;

        fileSaveDialog.setWindowTitle("Save selection to file");
        fileSaveDialog.setNameFilters({ "Selection files (*.json)" });
        fileSaveDialog.setDefaultSuffix(".json");

        connect(&fileSaveDialog, &QFileDialog::accepted, this, [this, &fileSaveDialog]() -> void {
            if (fileSaveDialog.selectedFiles().count() != 1)
                throw std::runtime_error("Only one file may be selected");

            QJsonDocument jsonDocument;

            QJsonObject jsonObject;

            jsonObject.insert("selection", QJsonArray::fromStringList(_optionsAction.getSelectedOptions()));

            jsonDocument.setObject(jsonObject);

            QFile jsonFile(fileSaveDialog.selectedFiles().first());

            if (jsonFile.open(QFile::WriteOnly)) {
                jsonFile.write(jsonDocument.toJson());
                _saveSelectionAction.setEnabled(false);
            }
        });

        fileSaveDialog.exec();
    });

    updateReadOnly();
}

OptionsAction::CheckableTableView::CheckableTableView(QWidget* parent /*= nullptr*/) :
    QTableView(parent)
{
    configure(this);
}

void OptionsAction::CheckableTableView::mousePressEvent(QMouseEvent* event)
{
    if (event->button() == Qt::LeftButton) {
        const auto index = indexAt(event->pos());

        if (index.isValid()) {
            auto model = this->model();

            if (model) {
                const auto value = model->data(index, Qt::CheckStateRole);

                if (value.isValid()) {
                    model->setData(index, (static_cast<Qt::CheckState>(value.toInt()) == Qt::Unchecked) ? Qt::Checked : Qt::Unchecked, Qt::CheckStateRole);
                    event->accept();
                    
                    return;
                }
            }
        }
    }

    QAbstractItemView::mousePressEvent(event);
}

void OptionsAction::CheckableTableView::configure(QTableView* tableView)
{
    Q_ASSERT(tableView);

    if (!tableView)
        return;

    tableView->setAlternatingRowColors(true);

    auto horizontalHeader   = tableView->horizontalHeader();
    auto verticalHeader     = tableView->verticalHeader();

    horizontalHeader->setVisible(false);
    horizontalHeader->setStretchLastSection(true);

    verticalHeader->setVisible(false);
    verticalHeader->setDefaultSectionSize(verticalHeader->fontMetrics().height());
}

}
