#include "CatalogFilterWidget.h"
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QJsonDocument>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QSettings>
#include <QSignalBlocker>
#include <QSpacerItem>
#include <QSpinBox>
#include <QVBoxLayout>
#include <cmath>

CatalogFilterWidget::CatalogFilterWidget(QWidget *parent)
    : QGroupBox(tr("Filtering"), parent) {
    setObjectName("groupBox");
    auto *root = new QVBoxLayout(this);

    // Row 1: Preset selector + Add new + Edit + spacer + Retrieve data
    m_topBarLayout = new QHBoxLayout;
    auto *labelFilter = new QLabel(tr("Filter"), this);
    m_comboBoxFilters = new QComboBox(this);
    m_comboBoxFilters->setObjectName("comboBoxFilters");
    m_comboBoxFilters->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_comboBoxFilters->setMinimumContentsLength(16);
    m_comboBoxFilters->setMaximumWidth(260);
    m_buttonAddNewFilter = new QPushButton(tr("Add new"), this);
    m_buttonAddNewFilter->setObjectName("buttonAddNewFilter");
    m_buttonEditFilters = new QPushButton(tr("Edit"), this);
    m_buttonEditFilters->setObjectName("buttonEditFilters");
    m_buttonEditFilters->setToolTip(
        tr("Show the different filter and allow do remove some (Default filter can't be removed)"));
    m_buttonRetrieveData = new QPushButton(tr("Retrieve data"), this);
    m_buttonRetrieveData->setObjectName("buttonRetrieveData");

    m_topBarLayout->addWidget(labelFilter);
    m_topBarLayout->addWidget(m_comboBoxFilters);
    m_topBarLayout->addWidget(m_buttonAddNewFilter);
    m_topBarLayout->addWidget(m_buttonEditFilters);
    m_topBarLayout->addStretch(1);
    m_topBarLayout->addWidget(m_buttonRetrieveData);
    root->addLayout(m_topBarLayout);

    // Row 2: SKU + Title + Product type + Brand + Region
    auto *row2 = new QHBoxLayout;
    row2->addWidget(new QLabel(tr("SKU"), this));
    m_lineEditSkuToContain = new QLineEdit(this);
    m_lineEditSkuToContain->setObjectName("lineEditSkuToContain");
    m_lineEditSkuToContain->setToolTip(tr("Part of the SKU it should contain"));
    row2->addWidget(m_lineEditSkuToContain);

    row2->addWidget(new QLabel(tr("Title"), this));
    m_lineEditTitle = new QLineEdit(this);
    m_lineEditTitle->setObjectName("lineEditTitle");
    row2->addWidget(m_lineEditTitle);

    row2->addWidget(new QLabel(tr("Product type"), this));
    m_comboBoxProductType = new ProductTypeSelector(this);
    m_comboBoxProductType->setObjectName("comboBoxProductType");
    m_comboBoxProductType->setMaximumWidth(220);
    row2->addWidget(m_comboBoxProductType);

    row2->addWidget(new QLabel(tr("Brand"), this));
    m_comboBoxBrand = new QComboBox(this);
    m_comboBoxBrand->setObjectName("comboBoxBrand");
    m_comboBoxBrand->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    m_comboBoxBrand->setMinimumContentsLength(10);
    m_comboBoxBrand->setMaximumWidth(200);
    m_comboBoxBrand->addItem(tr("All"), QString());
    row2->addWidget(m_comboBoxBrand);

    row2->addWidget(new QLabel(tr("Region"), this));
    m_comboBoxRegion = new QComboBox(this);
    m_comboBoxRegion->setObjectName("comboBoxRegion");
    m_comboBoxRegion->addItem(tr("All regions"), QString());
    m_comboBoxRegion->addItem(tr("Europe"), QStringLiteral("Europe"));
    m_comboBoxRegion->addItem(tr("Middle East"), QStringLiteral("Middle East"));
    m_comboBoxRegion->addItem(tr("Americas"), QStringLiteral("Americas"));
    m_comboBoxRegion->addItem(tr("Asia (cache only)"), QStringLiteral("Asia"));
    m_comboBoxRegion->setToolTip(
        tr("Filter to products present in this region. All regions shows all marketplaces."));
    row2->addWidget(m_comboBoxRegion);
    row2->addStretch(1);
    root->addLayout(row2);

    // Row 3: Size from + Size to + Min price + Max price + Min day inv.
    auto *row3 = new QHBoxLayout;
    row3->addWidget(new QLabel(tr("Size from"), this));
    m_lineEditSizeFrom = new QLineEdit(this);
    m_lineEditSizeFrom->setObjectName("lineEditSizeFrom");
    m_lineEditSizeFrom->setPlaceholderText(tr("FR size / XS"));
    row3->addWidget(m_lineEditSizeFrom);

    row3->addWidget(new QLabel(tr("Size to"), this));
    m_lineEditSizeTo = new QLineEdit(this);
    m_lineEditSizeTo->setObjectName("lineEditSizeTo");
    m_lineEditSizeTo->setPlaceholderText(tr("FR size / XL"));
    row3->addWidget(m_lineEditSizeTo);

    row3->addWidget(new QLabel(tr("Min price"), this));
    m_spinBoxPriceMin = new QDoubleSpinBox(this);
    m_spinBoxPriceMin->setObjectName("spinBoxPriceMin");
    row3->addWidget(m_spinBoxPriceMin);

    row3->addWidget(new QLabel(tr("Max price"), this));
    m_spinBoxPriceMax = new QDoubleSpinBox(this);
    m_spinBoxPriceMax->setObjectName("spinBoxPriceMax");
    row3->addWidget(m_spinBoxPriceMax);

    for (auto *spin : {m_spinBoxPriceMin, m_spinBoxPriceMax}) {
        spin->setRange(0, 100000000);
        spin->setDecimals(2);
        spin->setSpecialValueText(tr("Any"));
        spin->setSuffix(QStringLiteral(" EUR"));
    }

    row3->addWidget(new QLabel(tr("Min day inv."), this));
    m_spinBoxInvLeftDays = new QSpinBox(this);
    m_spinBoxInvLeftDays->setObjectName("spinBoxInvLeftDays");
    m_spinBoxInvLeftDays->setRange(0, 1000000);
    m_spinBoxInvLeftDays->setSpecialValueText(tr("Any"));
    m_spinBoxInvLeftDays->setToolTip(
        tr("Include at least this many estimated inventory days. Zero sales means zero days."));
    row3->addWidget(m_spinBoxInvLeftDays);
    row3->addStretch(1);
    root->addLayout(row3);

    // Extra rows slot for host panes
    m_extraRowsLayout = new QVBoxLayout;
    m_extraRowsLayout->setContentsMargins(0, 0, 0, 0);
    root->addLayout(m_extraRowsLayout);

    // Signals
    connect(m_comboBoxFilters, qOverload<int>(&QComboBox::currentIndexChanged), this,
            [this](int idx) {
                if (!m_loading)
                    loadPreset(idx);
            });
    connect(m_comboBoxProductType, &ProductTypeSelector::selectionChanged, this,
            &CatalogFilterWidget::onControlEdited);
    for (auto *edit : {m_lineEditSkuToContain, m_lineEditTitle, m_lineEditSizeFrom, m_lineEditSizeTo})
        connect(edit, &QLineEdit::textChanged, this, &CatalogFilterWidget::onControlEdited);
    for (auto *combo : {m_comboBoxBrand, m_comboBoxRegion})
        connect(combo, &QComboBox::currentTextChanged, this, &CatalogFilterWidget::onControlEdited);
    for (auto *spin : {m_spinBoxPriceMin, m_spinBoxPriceMax})
        connect(spin, qOverload<double>(&QDoubleSpinBox::valueChanged), this,
                &CatalogFilterWidget::onControlEdited);
    connect(m_spinBoxInvLeftDays, qOverload<int>(&QSpinBox::valueChanged), this,
            &CatalogFilterWidget::onControlEdited);

    connect(m_buttonAddNewFilter, &QPushButton::clicked, this, &CatalogFilterWidget::onAddNewFilter);
    connect(m_buttonEditFilters, &QPushButton::clicked, this, &CatalogFilterWidget::onEditFilters);
    connect(m_buttonRetrieveData, &QPushButton::clicked, this, &CatalogFilterWidget::retrieveRequested);
}

void CatalogFilterWidget::configurePersistence(QSettings *settings, const QString &prefix,
                                               const QJsonArray &seedPresets) {
    m_settings = settings;
    m_prefix = prefix;

    const QSignalBlocker blocker(m_comboBoxFilters);
    m_loading = true;
    m_comboBoxFilters->clear();
    m_filters = m_settings
                    ? QJsonDocument::fromJson(m_settings->value(m_prefix + "/filters").toByteArray()).array()
                    : QJsonArray{};
    if (m_filters.isEmpty()) {
        if (!seedPresets.isEmpty()) {
            m_filters = seedPresets;
        } else {
            m_filters.append(QJsonObject{{"name", "Default"}});
        }
    }
    // Index 0 is always the canonical Default filter.
    auto first = m_filters[0].toObject();
    if (first.value("name").toString() != QStringLiteral("Default")) {
        if (m_filters[0].toObject().contains("name") && !m_filters[0].toObject().value("name").toString().isEmpty() && !seedPresets.isEmpty()) {
            // Prepend Default if caller passed non-Default seed presets.
            m_filters.prepend(QJsonObject{{"name", "Default"}});
        } else {
            first["name"] = QStringLiteral("Default");
            m_filters[0] = first;
        }
    } else {
        first["name"] = QStringLiteral("Default");
        m_filters[0] = first;
    }

    for (const auto &f : m_filters)
        m_comboBoxFilters->addItem(f.toObject().value("name").toString());

    const int savedIdx = m_settings ? m_settings->value(m_prefix + "/filterIndex", 0).toInt() : 0;
    const int selected = qBound(0, savedIdx, m_filters.size() - 1);
    m_comboBoxFilters->setCurrentIndex(selected);
    m_loading = false;
}

void CatalogFilterWidget::setExtraPresetHooks(std::function<void(QJsonObject &)> onSave,
                                              std::function<void(const QJsonObject &)> onLoad) {
    m_onSaveExtra = std::move(onSave);
    m_onLoadExtra = std::move(onLoad);
}

void CatalogFilterWidget::loadCurrentPreset() {
    loadPreset(m_comboBoxFilters->currentIndex());
}

void CatalogFilterWidget::loadPreset(int index) {
    if (index < 0 || index >= m_filters.size())
        return;
    m_loading = true;
    const auto o = m_filters[index].toObject();
    {
        const QSignalBlocker bRegion(m_comboBoxRegion);
        const QSignalBlocker bSku(m_lineEditSkuToContain);
        const QSignalBlocker bTitle(m_lineEditTitle);
        const QSignalBlocker bFrom(m_lineEditSizeFrom);
        const QSignalBlocker bTo(m_lineEditSizeTo);
        const QSignalBlocker bBrand(m_comboBoxBrand);
        const QSignalBlocker bType(m_comboBoxProductType);
        const QSignalBlocker bMin(m_spinBoxPriceMin);
        const QSignalBlocker bMax(m_spinBoxPriceMax);
        const QSignalBlocker bDays(m_spinBoxInvLeftDays);

        m_comboBoxRegion->setCurrentIndex(
            qMax(0, m_comboBoxRegion->findData(o.value("region").toString())));
        m_lineEditSkuToContain->setText(o.value("sku").toString());
        m_lineEditTitle->setText(o.value("title").toString());
        m_lineEditSizeFrom->setText(o.value("from").toString());
        m_lineEditSizeTo->setText(o.value("to").toString());

        const QString brand = o.value("brand").toString();
        int brandIdx = m_comboBoxBrand->findData(brand);
        if (brandIdx < 0 && !brand.isEmpty()) {
            m_comboBoxBrand->addItem(brand, brand);
            brandIdx = m_comboBoxBrand->count() - 1;
        }
        m_comboBoxBrand->setCurrentIndex(qMax(0, brandIdx));

        QStringList types;
        if (o.contains("types")) {
            for (const auto &value : o.value("types").toArray()) {
                if (value.isString() && !value.toString().isEmpty())
                    types << value.toString();
            }
        } else if (!o.value("type").toString().isEmpty()) {
            types << o.value("type").toString();
        }
        m_comboBoxProductType->setSelectedValues(types);

        m_spinBoxPriceMin->setValue(o.value("min").toDouble());
        m_spinBoxPriceMax->setValue(o.value("max").toDouble());
        m_spinBoxInvLeftDays->setValue(o.value("days").toInt());
    }
    if (m_onLoadExtra)
        m_onLoadExtra(o);
    m_loading = false;
    emit filterChanged();
}

void CatalogFilterWidget::saveCurrentPreset() {
    if (m_loading || !m_settings || m_prefix.isEmpty())
        return;
    const int i = m_comboBoxFilters->currentIndex();
    if (i < 0 || i >= m_filters.size())
        return;
    const auto f = currentFilter();
    auto o = m_filters[i].toObject();
    o["region"] = f.region;
    o["sku"] = f.sku;
    o["title"] = f.title;
    o["brand"] = f.brand;
    o.remove("type"); // migrate legacy single-choice presets on save
    o["types"] = QJsonArray::fromStringList(f.productTypes);
    o["from"] = f.sizeFrom;
    o["to"] = f.sizeTo;
    o["min"] = f.minPrice;
    o["max"] = f.maxPrice;
    o["days"] = f.minDays;
    if (m_onSaveExtra)
        m_onSaveExtra(o);
    m_filters[i] = o;
    m_settings->setValue(m_prefix + "/filters", QJsonDocument(m_filters).toJson(QJsonDocument::Compact));
    m_settings->setValue(m_prefix + "/filterIndex", i);
}

PricingFilterProxy::Filter CatalogFilterWidget::currentFilter() const {
    PricingFilterProxy::Filter f;
    f.region = m_comboBoxRegion->currentData().toString();
    f.sku = m_lineEditSkuToContain->text().trimmed();
    f.title = m_lineEditTitle->text().trimmed();
    f.brand = m_comboBoxBrand->currentData().toString();
    f.productTypes = m_comboBoxProductType->selectedValues();
    f.sizeFrom = m_lineEditSizeFrom->text().trimmed();
    f.sizeTo = m_lineEditSizeTo->text().trimmed();
    f.minPrice = m_spinBoxPriceMin->value();
    f.maxPrice = m_spinBoxPriceMax->value();
    f.minDays = m_spinBoxInvLeftDays->value();
    return f;
}

void CatalogFilterWidget::setAvailableChoices(const QSet<QString> &brands, const QSet<QString> &types) {
    {
        QSignalBlocker b(m_comboBoxBrand);
        const QString selected = m_comboBoxBrand->currentData().toString();
        m_comboBoxBrand->clear();
        m_comboBoxBrand->addItem(tr("All"), QString());
        auto names = brands.values();
        names.sort();
        for (const auto &name : names)
            m_comboBoxBrand->addItem(name, name);
        if (!selected.isEmpty() && m_comboBoxBrand->findData(selected) < 0)
            m_comboBoxBrand->addItem(selected, selected);
        m_comboBoxBrand->setCurrentIndex(qMax(0, m_comboBoxBrand->findData(selected)));
    }
    m_comboBoxProductType->setChoices(types);
}

bool CatalogFilterWidget::hasValidBounds() const {
    const auto f = currentFilter();
    if (f.maxPrice > 0 && f.minPrice > f.maxPrice)
        return false;
    for (const auto &bound : {f.sizeFrom, f.sizeTo}) {
        if (!bound.isEmpty() && !std::isfinite(Pricing::sizeOrder(bound)))
            return false;
    }
    return true;
}

QStringList CatalogFilterWidget::activeFilterSummaryLines() const {
    const auto f = currentFilter();
    QStringList lines;
    if (!f.region.isEmpty())
        lines << tr("Region: %1").arg(m_comboBoxRegion->currentText());
    if (!f.sku.isEmpty())
        lines << tr("SKU contains: %1").arg(f.sku);
    if (!f.title.isEmpty())
        lines << tr("Title contains: %1").arg(f.title);
    if (!f.brand.isEmpty())
        lines << tr("Brand: %1").arg(f.brand);
    if (!f.productTypes.isEmpty())
        lines << tr("Product type: %1").arg(f.productTypes.join(", "));
    if (!f.sizeFrom.isEmpty() || !f.sizeTo.isEmpty())
        lines << tr("Size: %1 – %2")
                     .arg(f.sizeFrom.isEmpty() ? tr("Any") : f.sizeFrom,
                          f.sizeTo.isEmpty() ? tr("Any") : f.sizeTo);
    if (f.minPrice > 0 || f.maxPrice > 0)
        lines << tr("Price: %1 – %2 EUR")
                     .arg(f.minPrice > 0 ? QString::number(f.minPrice, 'f', 2) : tr("Any"),
                          f.maxPrice > 0 ? QString::number(f.maxPrice, 'f', 2) : tr("Any"));
    if (f.minDays > 0)
        lines << tr("Min days inv.: %1").arg(f.minDays);
    return lines;
}

void CatalogFilterWidget::insertTopBarWidgetBeforeRetrieve(QWidget *widget) {
    if (!widget || !m_topBarLayout)
        return;
    const int idx = m_topBarLayout->indexOf(m_buttonRetrieveData);
    m_topBarLayout->insertWidget(idx >= 0 ? idx : m_topBarLayout->count(), widget);
}

QString CatalogFilterWidget::currentRegionText() const {
    return m_comboBoxRegion ? m_comboBoxRegion->currentText() : QString{};
}

void CatalogFilterWidget::setRetrieveButtonText(const QString &text) {
    if (m_buttonRetrieveData)
        m_buttonRetrieveData->setText(text);
}

int CatalogFilterWidget::currentPresetIndex() const {
    return m_comboBoxFilters ? m_comboBoxFilters->currentIndex() : -1;
}

void CatalogFilterWidget::onControlEdited() {
    if (m_loading)
        return;
    emit filterChanged();
}

void CatalogFilterWidget::onAddNewFilter() {
    bool ok = false;
    const QString name =
        QInputDialog::getText(this, tr("New filter"), tr("Name"), QLineEdit::Normal, {}, &ok).trimmed();
    if (!ok || name.isEmpty())
        return;
    if (m_comboBoxFilters->findText(name) >= 0) {
        QMessageBox::information(this, tr("Filter"), tr("That name already exists."));
        return;
    }
    saveCurrentPreset();
    auto f = m_filters[m_comboBoxFilters->currentIndex()].toObject();
    f["name"] = name;
    m_filters.append(f);
    m_comboBoxFilters->addItem(name);
    m_comboBoxFilters->setCurrentIndex(m_filters.size() - 1);
    saveCurrentPreset();
}

void CatalogFilterWidget::onEditFilters() {
    QMenu menu;
    auto *rename = menu.addAction(tr("Rename selected filter"));
    auto *remove = menu.addAction(tr("Delete selected filter"));
    const int selected = m_comboBoxFilters->currentIndex();
    rename->setEnabled(selected > 0);
    remove->setEnabled(selected > 0);
    auto *action =
        menu.exec(m_buttonEditFilters->mapToGlobal(QPoint(0, m_buttonEditFilters->height())));
    if (!action)
        return;
    if (action == rename) {
        bool ok = false;
        const QString name =
            QInputDialog::getText(this, tr("Rename filter"), tr("Name"), QLineEdit::Normal,
                                  m_comboBoxFilters->currentText(), &ok)
                .trimmed();
        if (!ok || name.isEmpty() || m_comboBoxFilters->findText(name) >= 0)
            return;
        auto f = m_filters[selected].toObject();
        f["name"] = name;
        m_filters[selected] = f;
        m_comboBoxFilters->setItemText(selected, name);
    } else if (action == remove) {
        const QSignalBlocker selectionSignals(m_comboBoxFilters);
        m_loading = true;
        m_filters.removeAt(selected);
        m_comboBoxFilters->removeItem(selected);
        m_comboBoxFilters->setCurrentIndex(0);
        m_loading = false;
        loadPreset(0);
    }
    saveCurrentPreset();
}
