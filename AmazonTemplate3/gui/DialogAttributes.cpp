#include <algorithm>

#include <QComboBox>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QMessageBox>
#include <QPointer>
#include <QProgressDialog>
#include <QPushButton>
#include <QScopeGuard>
#include <QTableWidget>
#include <QVBoxLayout>

#include <AttributeValueReplacedTable.h>
#include <AttributePossibleMissingTable.h>
#include <AttributeEquivalentTable.h>
#include <AttributeFlagsTable.h>
#include <AttributesMandatoryTable.h>
#include <TemplateFiller.h>
#include <Attribute.h>
#include <apis/AmazonCatalogApi.h>

#include "SettingsTable.h"
#include "DialogAddPossibleValues.h"
#include "DialogAddValueToReplace.h"
#include "DialogSuggestEquivalent.h"
#include "ComboBoxColumnDelegate.h"

#include "DialogAttributes.h"
#include "ui_DialogAttributes.h"

AbstractCli *DialogAttributes::SUGGESTION_CLI = nullptr;

void DialogAttributes::setSuggestionCli(AbstractCli *cli)
{
    SUGGESTION_CLI = cli;
}

AbstractCli *DialogAttributes::suggestionCli()
{
    return SUGGESTION_CLI;
}

DialogAttributes::DialogAttributes(TemplateFiller *templateFiller, QWidget *parent) :
    QDialog(parent),
    ui(new Ui::DialogAttributes)
{
    ui->setupUi(this);
    m_templateFiller = templateFiller;
    ui->tableViewEquivalences->setModel(m_templateFiller->attributeEquivalentTable());
    ui->tableViewFlags->setModel(m_templateFiller->attributeFlagsTable());
    ui->tableViewFlags->resizeColumnsToContents();
    ui->tableViewMandatory->setModel(m_templateFiller->mandatoryAttributesTable());
    ui->tableViewMandatory->resizeColumnsToContents();
    ui->tableViewMissingPossibleValues->setModel(m_templateFiller->attributePossibleMissingTable());
    ui->tableViewReplaced->setModel(m_templateFiller->attributeValueReplacedTable());
    _setupReplacedDelegate();
    _connectSlots();
}

DialogAttributes::~DialogAttributes()
{
    delete ui;
}

QCoro::Task<bool> DialogAttributes::editAttributes(
        TemplateFiller *templateFiller, const QString &title, const QString &message,
        const FillerSelectable::MissingValueInfo &info)
{
    bool showIntroMessage = true;
    if (SUGGESTION_CLI != nullptr
            && !info.fieldIdAmzV02.isEmpty()
            && !info.fromValue.isEmpty()
            && !info.possibleValues.isEmpty())
    {
        DialogSuggestEquivalent dialogSuggest(SUGGESTION_CLI, title, message, info);
        const int ret = dialogSuggest.exec();
        if (ret == QDialog::Accepted)
        {
            const QString &chosenValue = dialogSuggest.selectedValue();
            if (!chosenValue.isEmpty())
            {
                templateFiller->attributeEquivalentTable()->recordAttribute(
                            info.fieldIdAmzV02, {info.fromValue, chosenValue});
                co_return true;
            }
        }
        else if (!dialogSuggest.editManuallyRequested())
        {
            co_return false;
        }
        showIntroMessage = false; // The suggestion dialog already displayed the error
    }
    if (showIntroMessage)
    {
        QMessageBox::information(
                    nullptr,
                    title,
                    tr("You will be asked to fix the following error") + ". " + message);
    }
    DialogAttributes dialog(templateFiller);
    auto ret = dialog.exec();
    co_return ret == QDialog::Accepted;
}

void DialogAttributes::_setupReplacedDelegate()
{
    const auto &locales = m_templateFiller->getTargetTemplateLocales();
    QStringList countryCodes, langCodes;
    for (const auto &locale : locales)
    {
        if (!countryCodes.contains(locale.countryCode)) countryCodes.append(locale.countryCode);
        if (!langCodes.contains(locale.langCode))       langCodes.append(locale.langCode);
    }
    std::sort(countryCodes.begin(), countryCodes.end());
    std::sort(langCodes.begin(), langCodes.end());

    QStringList fieldIds = m_templateFiller->getAllFieldIds().values();
    std::sort(fieldIds.begin(), fieldIds.end());

    // Columns: 0=Marketplace, 1=Country, 2=Lang, 3=ProductType, 4=FieldId, 5=From, 6=To
    QHash<int, QStringList> columnItems{
        {0, Attribute::MARKETPLACES},
        {1, countryCodes},
        {2, langCodes},
        {4, fieldIds}
    };
    ui->tableViewReplaced->setItemDelegate(new ComboBoxColumnDelegate(columnItems, this));
}

void DialogAttributes::_connectSlots()
{
    connect(ui->buttonMissingPossibleAdd,
            &QPushButton::clicked,
            this,
            &DialogAttributes::missingPossibleAdd);
    connect(ui->buttonMissingPossibleRemove,
            &QPushButton::clicked,
            this,
            &DialogAttributes::missingPossibleRemove);
    connect(ui->buttonMissingPossibleFillTodo,
            &QPushButton::clicked,
            this,
            &DialogAttributes::missingPossibleFillTodo);
    connect(ui->buttonReplacedAdd,
            &QPushButton::clicked,
            this,
            &DialogAttributes::replaceAdd);
    connect(ui->buttonReplacedRemove,
            &QPushButton::clicked,
            this,
            &DialogAttributes::replaceRemove);
    connect(ui->buttonAddFlag,
            &QPushButton::clicked,
            this,
            &DialogAttributes::flagsAdd);
    connect(ui->buttonRemoveEquivalence,
            &QPushButton::clicked,
            this,
            &DialogAttributes::equivalentRemove);
}

void DialogAttributes::missingPossibleAdd()
{
    DialogAddPossibleValues dialogMissing;
    auto ret = dialogMissing.exec();
    if (ret == QDialog::Accepted)
    {
        m_templateFiller->attributePossibleMissingTable()->recordAttribute(
                    dialogMissing.getMarketplaceId(),
                    dialogMissing.getCountryCode(),
                    dialogMissing.getLangCode(),
                    dialogMissing.getProductType(),
                    dialogMissing.getAttributeId(),
                    dialogMissing.getPossibleValues());
    }
}

void DialogAttributes::missingPossibleRemove()
{
    const auto &selIndexes
            = ui->tableViewMissingPossibleValues
            ->selectionModel()->selectedIndexes();
    if (selIndexes.size() > 0)
    {
        m_templateFiller->attributePossibleMissingTable()->remove(selIndexes[0]);
    }
}

namespace {

int countCoveredAttrs(const QStringList &targetAttrs,
                      const QHash<QString, QStringList> &attrMap)
{
    int count = 0;
    for (const QString &attr : targetAttrs)
    {
        if (!attrMap.value(attr).isEmpty())
            ++count;
    }
    return count;
}

QString formatLocaleDisplay(const QString &localeKey)
{
    const QStringList parts = localeKey.split(QLatin1Char('|'));
    if (parts.size() == 2)
        return QStringLiteral("%1 (%2)").arg(parts[0], parts[1]);
    return localeKey;
}

QString buildFallbackPreview(const QStringList &targetAttrs,
                             const QHash<QString, QStringList> &attrMap)
{
    QStringList chunks;
    for (const QString &attr : targetAttrs)
    {
        const QStringList vals = attrMap.value(attr);
        if (vals.isEmpty())
        {
            chunks << QStringLiteral("%1: (missing)").arg(attr);
            continue;
        }
        QStringList head = vals.mid(0, 4);
        QString sample = head.join(QStringLiteral("; "));
        if (vals.size() > 4)
            sample += QStringLiteral("; ...");
        chunks << QStringLiteral("%1 (%2): %3").arg(attr).arg(vals.size()).arg(sample);
    }
    return chunks.join(QStringLiteral("  |  "));
}

} // namespace

QStringList DialogAttributes::rankFallbackLocales(
        const QString &targetCountry,
        const QString &targetLang,
        const QStringList &targetAttributes,
        const QMap<QString, QHash<QString, QStringList>> &availableByLocale)
{
    const QString selfKey = targetCountry.trimmed().toUpper() + QLatin1Char('|')
            + targetLang.trimmed().toUpper();

    struct Candidate {
        QString key;
        int covered = 0;
        bool sameLang = false;
        int preferredRank = 99;
    };

    static const QStringList kPreferredOrder = {
        QStringLiteral("UK|EN"),
        QStringLiteral("FR|FR"),
        QStringLiteral("COM|EN"),
        QStringLiteral("DE|DE"),
        QStringLiteral("ES|ES"),
        QStringLiteral("IT|IT"),
        QStringLiteral("NL|NL"),
    };

    QList<Candidate> candidates;
    for (auto it = availableByLocale.cbegin(); it != availableByLocale.cend(); ++it)
    {
        if (it.key().compare(selfKey, Qt::CaseInsensitive) == 0)
            continue;
        const int covered = countCoveredAttrs(targetAttributes, it.value());
        if (covered <= 0)
            continue;

        const QString srcLang = it.key().section(QLatin1Char('|'), 1, 1);
        Candidate c;
        c.key = it.key();
        c.covered = covered;
        c.sameLang = (srcLang.compare(targetLang, Qt::CaseInsensitive) == 0);
        const int prefIdx = kPreferredOrder.indexOf(it.key().toUpper());
        c.preferredRank = (prefIdx >= 0) ? prefIdx : 99;
        candidates.append(c);
    }

    std::sort(candidates.begin(), candidates.end(), [](const Candidate &a, const Candidate &b) {
        if (a.covered != b.covered) return a.covered > b.covered;
        if (a.sameLang != b.sameLang) return a.sameLang > b.sameLang;
        if (a.preferredRank != b.preferredRank) return a.preferredRank < b.preferredRank;
        return a.key.compare(b.key, Qt::CaseInsensitive) < 0;
    });

    QStringList out;
    out.reserve(candidates.size());
    for (const Candidate &c : candidates)
        out.append(c.key);
    return out;
}

void DialogAttributes::missingPossibleFillTodo()
{
    if (m_fillingTodo)
        return;
    m_taskFillTodo = _fillMissingPossibleTodoAsync();
}

QCoro::Task<void> DialogAttributes::_fillMissingPossibleTodoAsync()
{
    m_fillingTodo = true;
    ui->buttonMissingPossibleFillTodo->setEnabled(false);
    auto busyGuard = qScopeGuard([this]() {
        m_fillingTodo = false;
        if (ui && ui->buttonMissingPossibleFillTodo)
            ui->buttonMissingPossibleFillTodo->setEnabled(true);
    });

    AttributePossibleMissingTable *table = m_templateFiller->attributePossibleMissingTable();
    if (!table)
        co_return;

    struct TodoRow {
        int row = -1;
        QString marketplace;
        QString country;
        QString lang;
        QString productType;
        QString attribute;
    };

    QMap<QString, QList<TodoRow>> groupedTodos;
    int totalTodos = 0;
    for (int r = 0; r < table->rowCount(); ++r)
    {
        const QString vals = table->data(table->index(r, 5)).toString().trimmed();
        if (!vals.isEmpty() && vals.compare(QStringLiteral("TODO"), Qt::CaseInsensitive) != 0)
            continue;

        TodoRow trRow;
        trRow.row = r;
        trRow.marketplace = table->data(table->index(r, 0)).toString().trimmed();
        trRow.country     = table->data(table->index(r, 1)).toString().trimmed();
        trRow.lang        = table->data(table->index(r, 2)).toString().trimmed();
        trRow.productType = table->data(table->index(r, 3)).toString().trimmed();
        trRow.attribute   = table->data(table->index(r, 4)).toString().trimmed();
        const QString key = QStringLiteral("%1|%2|%3|%4")
                .arg(trRow.marketplace, trRow.country, trRow.lang, trRow.productType);
        groupedTodos[key].append(trRow);
        ++totalTodos;
    }

    if (totalTodos == 0)
    {
        QMessageBox::information(this, tr("Fill TODO"), tr("No TODO rows to fill."));
        co_return;
    }

    // Step 1: Query Amazon SP-API Product Type Definitions in each TODO's own (country, lang).
    auto *st = SettingsTable::instance();
    AmazonCatalogApi api(
        st->value(SettingsTable::KEY_LWA_CLIENT_ID),
        st->value(SettingsTable::KEY_LWA_CLIENT_SECRET),
        st->value(SettingsTable::KEY_EU_LWA_REFRESH_TOKEN),
        st->value(SettingsTable::KEY_NA_LWA_REFRESH_TOKEN),
        st->value(SettingsTable::KEY_JP_LWA_REFRESH_TOKEN),
        st->value(SettingsTable::KEY_EU_SELLER_ID),
        st->value(SettingsTable::KEY_NA_SELLER_ID),
        st->value(SettingsTable::KEY_JP_SELLER_ID),
        st->value(SettingsTable::KEY_IMGBB_API_KEY),
        this);
    api.setMiddleEastCredentials(
        st->value(SettingsTable::KEY_AE_LWA_REFRESH_TOKEN),
        st->value(SettingsTable::KEY_AE_SELLER_ID),
        st->value(SettingsTable::KEY_SA_LWA_REFRESH_TOKEN),
        st->value(SettingsTable::KEY_SA_SELLER_ID));
    api.setImageHostConfig(st->imageHostConfig());

    auto *progress = new QProgressDialog(
                tr("Fetching possible values from Amazon SP-API..."),
                tr("Cancel"), 0, groupedTodos.size(), this);
    progress->setWindowModality(Qt::WindowModal);
    progress->setMinimumDuration(0);
    progress->setAutoClose(false);
    progress->setAutoReset(false);
    progress->setValue(0);
    progress->show();
    QPointer<QProgressDialog> progressGuard(progress);

    struct RemainingGroup {
        QString marketplace;
        QString country;
        QString lang;
        QString productType;
        QList<TodoRow> rows;
        QString apiNote;
    };

    int filledByApi = 0;
    int groupIdx = 0;
    bool canceled = false;
    QList<RemainingGroup> remainingGroups;

    for (auto it = groupedTodos.cbegin(); it != groupedTodos.cend(); ++it)
    {
        if (progressGuard && progressGuard->wasCanceled())
        {
            canceled = true;
            break;
        }
        const QList<TodoRow> &rows = it.value();
        const TodoRow &first = rows.first();
        QStringList attrs;
        for (const TodoRow &row : rows)
            attrs.append(row.attribute);

        if (progressGuard)
        {
            progressGuard->setLabelText(
                        tr("SP-API (%1/%2): %3 (%4) — %5")
                            .arg(groupIdx + 1)
                            .arg(groupedTodos.size())
                            .arg(first.country, first.lang, first.productType));
            progressGuard->setValue(groupIdx);
        }

        QHash<QString, QStringList> foundMap;
        QString apiErr;
        co_await api.fetchAttributePossibleValues(
                    first.country, first.lang, first.productType, attrs, &foundMap, &apiErr);

        RemainingGroup rem;
        rem.marketplace = first.marketplace;
        rem.country     = first.country;
        rem.lang        = first.lang;
        rem.productType = first.productType;
        rem.apiNote     = apiErr.isEmpty() ? tr("No dropdown list in SP-API schema") : apiErr;

        for (const TodoRow &row : rows)
        {
            const QStringList vals = foundMap.value(row.attribute);
            if (!vals.isEmpty())
            {
                table->setData(table->index(row.row, 5),
                               vals.join(QStringLiteral(";")),
                               Qt::EditRole);
                ++filledByApi;
            }
            else
            {
                rem.rows.append(row);
            }
        }
        if (!rem.rows.isEmpty())
            remainingGroups.append(rem);

        ++groupIdx;
        if (progressGuard)
            progressGuard->setValue(groupIdx);
    }

    if (progressGuard)
    {
        progressGuard->close();
        progressGuard->deleteLater();
    }

    if (canceled)
    {
        QMessageBox::information(
                    this,
                    tr("Fill TODO canceled"),
                    tr("Canceled. Filled %1 TODO row(s) from Amazon SP-API before stopping.")
                        .arg(filledByApi));
        co_return;
    }

    if (remainingGroups.isEmpty())
    {
        QMessageBox::information(
                    this,
                    tr("Fill TODO"),
                    tr("Filled all %1 TODO row(s) from Amazon SP-API.").arg(filledByApi));
        co_return;
    }

    // Step 2: Collect fallback possible values per (marketplace, productType) from loaded templates
    // + already-filled non-TODO rows in AttributePossibleMissingTable, then let the user choose
    // which country to copy values from for each remaining country/lang group.
    QHash<QString, QMap<QString, QHash<QString, QStringList>>> availableByMktPt;
    for (const RemainingGroup &g : remainingGroups)
    {
        const QString mktPtKey = g.marketplace + QLatin1Char('|') + g.productType.toUpper();
        if (!availableByMktPt.contains(mktPtKey))
        {
            availableByMktPt.insert(
                        mktPtKey,
                        m_templateFiller->collectAvailablePossibleValuesByCountry(
                            g.marketplace, g.productType));
        }
    }

    int remainingTodoCount = 0;
    for (const RemainingGroup &g : remainingGroups)
        remainingTodoCount += g.rows.size();

    QDialog fallbackDlg(this);
    fallbackDlg.setWindowTitle(tr("Choose fallback country for remaining TODOs"));
    fallbackDlg.resize(1100, 460);
    auto *layout = new QVBoxLayout(&fallbackDlg);

    const QString intro = (filledByApi > 0)
            ? tr("SP-API filled %1 TODO row(s). %2 TODO row(s) across %3 country/language group(s) "
                 "returned no dropdown list from SP-API.\n"
                 "Choose which country to copy possible values from for each row below:")
                  .arg(filledByApi).arg(remainingTodoCount).arg(remainingGroups.size())
            : tr("SP-API returned no dropdown list for %1 TODO row(s) across %2 country/language group(s).\n"
                 "Choose which country to copy possible values from for each row below:")
                  .arg(remainingTodoCount).arg(remainingGroups.size());
    auto *labelIntro = new QLabel(intro, &fallbackDlg);
    labelIntro->setWordWrap(true);
    layout->addWidget(labelIntro);

    auto *tbl = new QTableWidget(remainingGroups.size(), 6, &fallbackDlg);
    tbl->setHorizontalHeaderLabels({
        tr("Country / Lang"),
        tr("Product Type"),
        tr("Remaining TODO attributes"),
        tr("SP-API result"),
        tr("Copy values from"),
        tr("Preview")
    });
    tbl->verticalHeader()->hide();
    tbl->setSelectionMode(QAbstractItemView::NoSelection);

    QList<QComboBox *> combos;
    combos.reserve(remainingGroups.size());

    for (int i = 0; i < remainingGroups.size(); ++i)
    {
        const RemainingGroup &g = remainingGroups[i];
        const QString mktPtKey = g.marketplace + QLatin1Char('|') + g.productType.toUpper();
        const auto &availByLocale = availableByMktPt[mktPtKey];

        QStringList attrs;
        for (const TodoRow &r : g.rows)
            attrs.append(r.attribute);

        auto makeReadOnlyItem = [](const QString &text) {
            auto *item = new QTableWidgetItem(text);
            item->setFlags(item->flags() & ~Qt::ItemIsEditable);
            return item;
        };

        tbl->setItem(i, 0, makeReadOnlyItem(QStringLiteral("%1 (%2)").arg(g.country, g.lang)));
        tbl->setItem(i, 1, makeReadOnlyItem(g.productType));
        tbl->setItem(i, 2, makeReadOnlyItem(attrs.join(QStringLiteral(", "))));
        tbl->setItem(i, 3, makeReadOnlyItem(g.apiNote));

        auto *combo = new QComboBox(tbl);
        const QStringList ranked = rankFallbackLocales(g.country, g.lang, attrs, availByLocale);
        for (const QString &srcKey : ranked)
        {
            const int covered = countCoveredAttrs(attrs, availByLocale.value(srcKey));
            combo->addItem(
                        tr("%1 — %2/%3 attrs")
                            .arg(formatLocaleDisplay(srcKey))
                            .arg(covered)
                            .arg(attrs.size()),
                        srcKey);
        }
        if (ranked.isEmpty())
        {
            combo->addItem(tr("(No loaded template has values — skip)"), QString());
            combo->setEnabled(false);
        }
        else
        {
            combo->addItem(tr("(Skip — keep TODO)"), QString());
        }

        auto *previewItem = makeReadOnlyItem(QString());
        tbl->setItem(i, 5, previewItem);

        auto updatePreview = [previewItem, combo, attrs, availByLocale]() {
            const QString srcKey = combo->currentData().toString();
            if (srcKey.isEmpty())
            {
                previewItem->setText(QStringLiteral("(Skipped — keep TODO)"));
            }
            else
            {
                previewItem->setText(buildFallbackPreview(attrs, availByLocale.value(srcKey)));
            }
        };
        updatePreview();
        connect(combo, QOverload<int>::of(&QComboBox::currentIndexChanged),
                &fallbackDlg, [updatePreview](int) { updatePreview(); });

        tbl->setCellWidget(i, 4, combo);
        combos.append(combo);
    }

    tbl->resizeColumnsToContents();
    tbl->horizontalHeader()->setSectionResizeMode(5, QHeaderView::Stretch);
    layout->addWidget(tbl);

    auto *buttonBox = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &fallbackDlg);
    if (QPushButton *okBtn = buttonBox->button(QDialogButtonBox::Ok))
        okBtn->setText(tr("Apply selected"));
    connect(buttonBox, &QDialogButtonBox::accepted, &fallbackDlg, &QDialog::accept);
    connect(buttonBox, &QDialogButtonBox::rejected, &fallbackDlg, &QDialog::reject);
    layout->addWidget(buttonBox);

    int filledByFallback = 0;
    int stillTodo = 0;
    if (fallbackDlg.exec() == QDialog::Accepted)
    {
        for (int i = 0; i < remainingGroups.size(); ++i)
        {
            const RemainingGroup &g = remainingGroups[i];
            const QString srcKey = combos[i]->currentData().toString();
            const QString mktPtKey = g.marketplace + QLatin1Char('|') + g.productType.toUpper();
            const auto srcAttrMap = srcKey.isEmpty()
                    ? QHash<QString, QStringList>{}
                    : availableByMktPt[mktPtKey].value(srcKey);

            for (const TodoRow &row : g.rows)
            {
                const QStringList vals = srcAttrMap.value(row.attribute);
                if (!vals.isEmpty())
                {
                    table->setData(table->index(row.row, 5),
                                   vals.join(QStringLiteral(";")),
                                   Qt::EditRole);
                    ++filledByFallback;
                }
                else
                {
                    ++stillTodo;
                }
            }
        }
    }
    else
    {
        stillTodo = remainingTodoCount;
    }

    QMessageBox::information(
                this,
                tr("Fill TODO complete"),
                tr("Filled from Amazon SP-API: %1\nFilled from fallback country: %2\nStill TODO: %3")
                    .arg(filledByApi)
                    .arg(filledByFallback)
                    .arg(stillTodo));
    co_return;
}

void DialogAttributes::replaceAdd()
{
    DialogAddValueToReplace dialogReplace(m_templateFiller, this);
    auto ret = dialogReplace.exec();
    if (ret == QDialog::Accepted)
    {
        m_templateFiller->attributeValueReplacedTable()->recordAttribute(
                    dialogReplace.getMarketplace(),
                    dialogReplace.getCountryCode(),
                    dialogReplace.getLangCode(),
                    dialogReplace.getProductType(),
                    dialogReplace.getAttributeId(),
                    dialogReplace.getValueFrom(),
                    dialogReplace.getValueTo());
    }
}

void DialogAttributes::replaceRemove()
{
    const auto &selIndexes
            = ui->tableViewReplaced
            ->selectionModel()->selectedIndexes();
    if (selIndexes.size() > 0)
    {
        m_templateFiller->attributeValueReplacedTable()->remove(selIndexes[0]);
    }
}

void DialogAttributes::equivalentRemove()
{
    const auto &selIndexes
            = ui->tableViewEquivalences
            ->selectionModel()->selectedIndexes();
    if (selIndexes.size() > 0)
    {
        m_templateFiller->attributeEquivalentTable()->remove(selIndexes[0]);
    }
}

void DialogAttributes::flagsAdd()
{
    const auto &fieldIds = m_templateFiller->getAllFieldIds();
    const auto &marketplace = m_templateFiller->marketplaceFrom();
    const auto &unrecordedFieldIds = m_templateFiller->attributeFlagsTable()->getUnrecordedFieldIds(
                marketplace, fieldIds);
    if (unrecordedFieldIds.isEmpty())
    {
        QMessageBox::information(
                    this,
                    tr("No more flags"),
                    tr("There is no more flags to add."));
        return;
    }
    QStringList items{unrecordedFieldIds.begin(), unrecordedFieldIds.end()};
    items.sort();
    bool ok;
    QString item = QInputDialog::getItem(this, tr("Select attribute"),
                                         tr("Attribute:"), items, 0, false, &ok);
    if (ok && !item.isEmpty())
    {
        m_templateFiller->attributeFlagsTable()->recordAttribute({{marketplace, item}});
    }
}
