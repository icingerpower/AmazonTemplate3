#ifndef TABLESUGGESTEDPRODUCTS_H
#define TABLESUGGESTEDPRODUCTS_H

#include <QAbstractTableModel>
#include <QHash>
#include <QImage>
#include <QList>
#include <QString>

#include "ProductSuggestionEngine.h"

class TableSuggestedProducts : public QAbstractTableModel
{
    Q_OBJECT
public:
    enum Column {
        ColImage        = 0,
        ColProduct      = 1,
        ColSizes        = 2,
        ColMonthlySales = 3,
        ColMarketplaces = 4,
        ColCount        = 5
    };

    explicit TableSuggestedProducts(QObject *parent = nullptr);

    void setProducts(const QList<SuggestedProduct> &products);
    const QList<SuggestedProduct> &products() const { return m_products; }
    void clear();

    // Update thumbnail image for rows matching representativeAsin (and optionally record imagePath).
    void updateImageForAsin(const QString &asin, const QImage &image, const QString &savedPath = {});

    int rowCount(const QModelIndex &parent = {}) const override;
    int columnCount(const QModelIndex &parent = {}) const override;
    QVariant data(const QModelIndex &index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation,
                        int role = Qt::DisplayRole) const override;
    Qt::ItemFlags flags(const QModelIndex &index) const override;
    bool setData(const QModelIndex &index, const QVariant &value,
                 int role = Qt::EditRole) override;

private:
    QList<SuggestedProduct> m_products;
    QHash<QString, QImage>  m_thumbnailsByAsin;
};

#endif // TABLESUGGESTEDPRODUCTS_H
