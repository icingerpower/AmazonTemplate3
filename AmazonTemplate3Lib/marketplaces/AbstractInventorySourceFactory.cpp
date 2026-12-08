#include "AbstractInventorySourceFactory.h"

#include "AmazonFbaInventorySource.h"
#include "CjInventorySource.h"

AbstractInventorySourceFactory::Recorder::Recorder(AbstractInventorySourceFactory *factory)
{
    getFactories().append(factory);
}

const QList<AbstractInventorySourceFactory *> &AbstractInventorySourceFactory::ALL_SOURCE_FACTORIES()
{
    return getFactories();
}

QList<AbstractInventorySource *> AbstractInventorySourceFactory::buildAllInstances(QSettings *settings)
{
    QList<AbstractInventorySource *> all;
    for (auto *factory : getFactories())
        all << factory->createInstances(settings);
    return all;
}

AbstractInventorySource *AbstractInventorySourceFactory::findById(
    const QList<AbstractInventorySource *> &sources,
    const QString &sourceId)
{
    for (auto *src : sources) {
        if (src && src->id() == sourceId)
            return src;
    }
    return nullptr;
}

AbstractInventorySource *AbstractInventorySourceFactory::createSourceById(
    QSettings *settings,
    const QString &sourceId)
{
    for (auto *factory : getFactories()) {
        const QList<AbstractInventorySource *> instances = factory->createInstances(settings);
        AbstractInventorySource *matched = nullptr;
        for (auto *src : instances) {
            if (!matched && src && src->id() == sourceId)
                matched = src;
            else
                delete src;
        }
        if (matched)
            return matched;
    }
    return nullptr;
}

QList<AbstractInventorySourceFactory *> &AbstractInventorySourceFactory::getFactories()
{
    // Explicit registration (same pattern as AbstractFiller::ALL_FILLERS_SORTED):
    // a static library linker drops object files that are never referenced, so
    // pure static self-registration in the implementation files never runs.
    static QList<AbstractInventorySourceFactory *> list = []() {
        QList<AbstractInventorySourceFactory *> l;
        static AmazonFbaInventorySourceFactory amazonFba;
        l << &amazonFba;
        static CjInventorySourceFactory cjDropshipping;
        l << &cjDropshipping;
        // Octopia fulfillment: add its factory here.
        return l;
    }();
    return list;
}
