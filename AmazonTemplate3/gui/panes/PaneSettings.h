#ifndef PANESETTINGS_H
#define PANESETTINGS_H

#include <QList>
#include <QWidget>
#include <QCoro/QCoroTask>

#include "AbstractCli.h"
#include "TemuStoreModel.h"

QT_BEGIN_NAMESPACE
namespace Ui { class PaneSettings; }
QT_END_NAMESPACE

class PaneSettings : public QWidget
{
    Q_OBJECT

public:
    explicit PaneSettings(QWidget *parent = nullptr);
    ~PaneSettings();
    void setAvailableClis(const QList<AbstractCli *> &clis);

private:
    Ui::PaneSettings    *ui;
    QList<AbstractCli *> m_availableClis;
    TemuStoreModel      *m_temuStoreModel = nullptr;
    QCoro::Task<void>    m_testImageHostTask;

    void _connectSlots();
    void _loadSettings();
    void _updateImageHostVisibility();
    QCoro::Task<void> _testImageHostUpload();
};

#endif // PANESETTINGS_H
