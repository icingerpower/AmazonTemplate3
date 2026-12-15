#ifndef PANESETTINGS_H
#define PANESETTINGS_H

#include <QList>
#include <QPointer>
#include <QWidget>
#include <QCoro/QCoroTask>

#include "AbstractCli.h"
#include "TemuStoreModel.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QPushButton;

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
    QCoro::Task<void>    m_cjWarehousesTask;

    void _connectSlots();
    void _loadSettings();
    void _buildDynamicApiSections();
    void _wireCopyButton(QPushButton *button, QLineEdit *edit);
    void _updateImageHostVisibility();
    QCoro::Task<void> _testImageHostUpload();
    QCoro::Task<void> _loadCjWarehouses(QPointer<QPushButton> btnPtr,
                                        QPointer<QComboBox> comboPtr,
                                        QPointer<QLabel> lblPtr,
                                        QPointer<QLineEdit> idEdit);
};

#endif // PANESETTINGS_H
