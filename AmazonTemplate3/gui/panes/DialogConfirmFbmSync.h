#ifndef DIALOGCONFIRMFBM_SYNC_H
#define DIALOGCONFIRMFBM_SYNC_H

#include "marketplaces/TreeAmzFbmOfferModel.h"
#include <QDialog>
#include <QDir>
#include <QList>

class QLabel;
class QNetworkAccessManager;
class QPlainTextEdit;
class QPushButton;
class QTableWidget;

/// Confirmation dialog shown before submitting Amazon FBM offer creations (PUT LISTING_OFFER_ONLY)
/// and inventory quantity updates (PATCH fulfillment_availability) from CJ private inventory stock.
class DialogConfirmFbmSync : public QDialog
{
    Q_OBJECT
public:
    enum Column {
        ColImage = 0,     // Product thumbnail (always first column)
        ColCjSku,         // Checkable (when actionable) CJ variant SKU
        ColAmazonSku,     // Matched Amazon FBM SKU + ASIN / color / size
        ColQuantity,      // Available CJ stock quantity
        ColFbmAction,     // Create FBM offer vs Update qty only vs Create + Update vs Skipped / Unmapped
        ColMarketplaces,  // Per-marketplace prices / updates / skipped summary
        ColumnCount
    };

    explicit DialogConfirmFbmSync(const QList<TreeAmzFbmOfferModel::FbmSyncRow> &rows,
                                  const QDir &workingDir = {},
                                  QWidget *parent = nullptr);
    ~DialogConfirmFbmSync() override;

    /// Returns all executable FbmOfferAction items for rows currently checked by the user.
    QList<TreeAmzFbmOfferModel::FbmOfferAction> selectedActions() const;

    // Accessors for inspection and offline unit tests.
    QTableWidget *tableWidget() const { return m_table; }
    QLabel *summaryLabel() const { return m_summaryLabel; }
    QPushButton *submitButton() const { return m_btnSubmit; }
    QPushButton *detailsToggleButton() const { return m_btnToggleDetails; }
    QPlainTextEdit *detailsTextEdit() const { return m_detailsEdit; }

private:
    QString resolveLocalImagePath(const TreeAmzFbmOfferModel::FbmSyncRow &row) const;
    void startAsyncImageFetch(int tableRow, const QString &imageUrl);
    void populateTable();
    void updateSummaryAndDetails();
    void setAllActionableChecked(bool checked);

    QList<TreeAmzFbmOfferModel::FbmSyncRow> m_rows;
    QDir m_workingDir;
    QNetworkAccessManager *m_imgNam = nullptr;

    QLabel *m_summaryLabel = nullptr;
    QTableWidget *m_table = nullptr;
    QPlainTextEdit *m_detailsEdit = nullptr;
    QPushButton *m_btnSelectAll = nullptr;
    QPushButton *m_btnUnselectAll = nullptr;
    QPushButton *m_btnToggleDetails = nullptr;
    QPushButton *m_btnCancel = nullptr;
    QPushButton *m_btnSubmit = nullptr;
    bool m_updatingChecks = false;
};

#endif // DIALOGCONFIRMFBM_SYNC_H
