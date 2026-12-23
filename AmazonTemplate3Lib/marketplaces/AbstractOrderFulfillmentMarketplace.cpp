#include "AbstractOrderFulfillmentMarketplace.h"

#include "AmazonFbmOrderFulfillmentMarketplace.h"
#include "TemuOrderFulfillmentMarketplace.h"

int AbstractOrderFulfillmentMarketplace::countActionableOrders(
    const QList<TableMarketplaceOrders::OrderRow> &rows)
{
    int count = 0;
    for (const auto &r : rows) {
        if (!r.isReturnRequest)
            ++count;
    }
    return count;
}

AbstractOrderFulfillmentMarketplace::Recorder::Recorder(
    AbstractOrderFulfillmentMarketplace *marketplace)
{
    if (marketplace && !getMarketplaces().contains(marketplace))
        getMarketplaces().append(marketplace);
}

const QList<AbstractOrderFulfillmentMarketplace *> &
AbstractOrderFulfillmentMarketplace::ALL_MARKETPLACES()
{
    return getMarketplaces();
}

AbstractOrderFulfillmentMarketplace *
AbstractOrderFulfillmentMarketplace::findById(const QString &id)
{
    for (auto *m : getMarketplaces()) {
        if (m && m->id() == id)
            return m;
    }
    return nullptr;
}

QList<AbstractOrderFulfillmentMarketplace *> &
AbstractOrderFulfillmentMarketplace::getMarketplaces()
{
    // Explicit built-in registration prevents static-lib linker stripping
    // (same pattern as AbstractTargetMarketplaceFactory::getFactories()).
    static QList<AbstractOrderFulfillmentMarketplace *> list = []() {
        QList<AbstractOrderFulfillmentMarketplace *> l;
        static TemuOrderFulfillmentMarketplace temu;
        static AmazonFbmOrderFulfillmentMarketplace amazonFbm;
        l << &temu << &amazonFbm;
        // Future order-fulfillment marketplaces (e.g. TikTok Shop): add here.
        return l;
    }();
    return list;
}
