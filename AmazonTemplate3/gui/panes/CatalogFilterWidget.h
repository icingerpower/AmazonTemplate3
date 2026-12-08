#ifndef CATALOGFILTERWIDGET_H
#define CATALOGFILTERWIDGET_H

#include "gui/panes/ProductTypeSelector.h"
#include "pricing/TableAmazonPricing.h"
#include <QGroupBox>
#include <QJsonArray>
#include <QJsonObject>
#include <QSet>
#include <functional>

class QComboBox;
class QDoubleSpinBox;
class QHBoxLayout;
class QLineEdit;
class QPushButton;
class QSettings;
class QSpinBox;
class QVBoxLayout;

/// Reusable catalog filtering group box shared by PanePricing and PaneAmzFbmOffer.
/// Preserves the exact widget objectNames expected by PricingEditorTests.
class CatalogFilterWidget : public QGroupBox {
    Q_OBJECT
  public:
    explicit CatalogFilterWidget(QWidget *parent = nullptr);

    /// Configure settings persistence under `<prefix>/filters` and `<prefix>/filterIndex`.
    /// When no saved filters exist, `seedPresets` (if non-empty) populates the initial presets;
    /// index 0 is always forced to name `"Default"` and cannot be renamed or deleted.
    void configurePersistence(QSettings *settings, const QString &prefix,
                              const QJsonArray &seedPresets = {});

    /// Optional hooks allowing a host pane (e.g. PanePricing) to save/load extra pane-specific
    /// keys inside each filter preset JSON object.
    void setExtraPresetHooks(std::function<void(QJsonObject &)> onSave,
                             std::function<void(const QJsonObject &)> onLoad);

    /// Load the currently selected preset into the UI controls and emit `filterChanged()`.
    void loadCurrentPreset();

    /// Load preset at `index` into the UI controls and emit `filterChanged()`.
    void loadPreset(int index);

    /// Persist the current UI state into the active preset and write to QSettings.
    void saveCurrentPreset();

    /// Read the active filter values from the UI controls.
    PricingFilterProxy::Filter currentFilter() const;

    /// Update the available Brand and Product Type choices while preserving selections.
    void setAvailableChoices(const QSet<QString> &brands, const QSet<QString> &types);

    /// Returns true if price and size bounds are syntactically/logically valid.
    bool hasValidBounds() const;

    /// Human-readable summary lines describing active (non-empty) filters.
    QStringList activeFilterSummaryLines() const;

    /// Insert a host-specific widget into the top bar right before `Retrieve data`.
    void insertTopBarWidgetBeforeRetrieve(QWidget *widget);

    /// Layout below the standard filter rows where host panes can append extra filter rows.
    QVBoxLayout *extraRowsLayout() const { return m_extraRowsLayout; }

    QComboBox *regionComboBox() const { return m_comboBoxRegion; }
    QString currentRegionText() const;
    QPushButton *retrieveButton() const { return m_buttonRetrieveData; }
    void setRetrieveButtonText(const QString &text);

    int presetCount() const { return m_filters.size(); }
    int currentPresetIndex() const;

  signals:
    void filterChanged();
    void retrieveRequested();

  private:
    void onControlEdited();
    void onAddNewFilter();
    void onEditFilters();

    QSettings *m_settings = nullptr;
    QString m_prefix;
    QJsonArray m_filters;
    bool m_loading = false;

    std::function<void(QJsonObject &)> m_onSaveExtra;
    std::function<void(const QJsonObject &)> m_onLoadExtra;

    QHBoxLayout *m_topBarLayout = nullptr;
    QVBoxLayout *m_extraRowsLayout = nullptr;

    QComboBox *m_comboBoxFilters = nullptr;
    QPushButton *m_buttonAddNewFilter = nullptr;
    QPushButton *m_buttonEditFilters = nullptr;
    QPushButton *m_buttonRetrieveData = nullptr;

    QLineEdit *m_lineEditSkuToContain = nullptr;
    QLineEdit *m_lineEditTitle = nullptr;
    ProductTypeSelector *m_comboBoxProductType = nullptr;
    QComboBox *m_comboBoxBrand = nullptr;
    QComboBox *m_comboBoxRegion = nullptr;

    QLineEdit *m_lineEditSizeFrom = nullptr;
    QLineEdit *m_lineEditSizeTo = nullptr;
    QDoubleSpinBox *m_spinBoxPriceMin = nullptr;
    QDoubleSpinBox *m_spinBoxPriceMax = nullptr;
    QSpinBox *m_spinBoxInvLeftDays = nullptr;
};

#endif // CATALOGFILTERWIDGET_H
