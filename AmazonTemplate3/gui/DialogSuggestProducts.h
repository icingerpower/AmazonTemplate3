#ifndef DIALOGSUGGESTPRODUCTS_H
#define DIALOGSUGGESTPRODUCTS_H

#include <QCoro/QCoroTask>
#include <QDialog>
#include <QDir>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>
#include <memory>

#include "marketplaces/ProductSuggestionEngine.h"

class QLabel;
class QLineEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QStackedWidget;
class QTableView;
class QTableWidget;
class TableSuggestedProducts;

class DialogSuggestProducts : public QDialog
{
    Q_OBJECT
public:
    // Step-by-step wizard constructor ("Suggest product to list")
    DialogSuggestProducts(const QDir &workingDir,
                          const QList<StockRecord> &sourceInventory,
                          const QList<TargetPlatformInventory> &targetPlatforms,
                          QWidget *parent = nullptr);

    // Saved snapshot viewer constructor ("View latest results")
    DialogSuggestProducts(const QDir &workingDir,
                          const SavedSuggestionSnapshot &savedSnapshot,
                          QWidget *parent = nullptr);

    ~DialogSuggestProducts() override;

signals:
    void resultsSaved();

protected:
    void done(int result) override;

private:
    friend class ProductSuggestionTests;
    void _buildUi();
    void _buildStep1Page();
    void _buildStep2Page();
    void _buildStep3Page();

    void _updateNavigationButtons();
    void _populateProductTypeTable(const QList<ProductTypeSummary> &summaries);
    void _applyTypeFilter(const QString &filterText);
    QStringList _checkedProductTypes() const;
    int _checkedProductTypeCount() const;

    void _populateRulesTable(const QStringList &selectedTypes);
    QList<ProductTypeRule> _currentRules() const;
    void _saveRulesToSettings(const QList<ProductTypeRule> &rules) const;

    void _onBack();
    void _onNext();
    void _onSaveResults();
    void _showResultsContextMenu(const QPoint &pos);

    QCoro::Task<void> _initStep1Metadata();
    QCoro::Task<void> _computeStep3Suggestions(QList<ProductTypeRule> rules);
    QCoro::Task<void> _loadMissingThumbnails(QList<SuggestedProduct> products);

    bool m_viewSavedMode = false;
    bool m_busy          = false;
    QDir m_workingDir;

    QList<StockRecord>                m_sourceInventory;
    QList<TargetPlatformInventory>    m_targetPlatforms;
    QHash<QString, SkuCatalogMeta>    m_metaBySkuLower;
    QList<ProductTypeRule>            m_lastComputedRules;

    std::shared_ptr<bool> m_cancelled;

    // Header & navigation widgets
    QLabel         *m_stepTitleLabel  = nullptr;
    QStackedWidget *m_stack           = nullptr;
    QPushButton    *m_backBtn         = nullptr;
    QPushButton    *m_nextBtn         = nullptr;
    QPushButton    *m_saveResultsBtn  = nullptr;
    QPushButton    *m_closeBtn        = nullptr;

    // Step 1 widgets (Product type selection)
    QLabel         *m_step1StatusLabel = nullptr;
    QProgressBar   *m_step1ProgressBar = nullptr;
    QLineEdit      *m_typeFilterEdit   = nullptr;
    QTableWidget   *m_typesTable       = nullptr;

    // Step 2 widgets (Per-product-type min sizes & min units)
    QSpinBox       *m_defaultMinSizesSpin = nullptr;
    QSpinBox       *m_defaultMinUnitsSpin = nullptr;
    QTableWidget   *m_rulesTable          = nullptr;
    QHash<QString, QPair<int, int>> m_sessionRulesByType; // type -> (minSizes, minUnits)

    // Step 3 widgets (Suggested products table)
    QLabel                 *m_step3SummaryLabel = nullptr;
    QProgressBar           *m_step3ProgressBar  = nullptr;
    QTableView             *m_resultsView       = nullptr;
    TableSuggestedProducts *m_resultsModel      = nullptr;

    // Coroutine frames retained as members to prevent premature destruction
    QCoro::Task<void> m_metaTask;
    QCoro::Task<void> m_computeTask;
    QCoro::Task<void> m_imageTask;
};

#endif // DIALOGSUGGESTPRODUCTS_H
