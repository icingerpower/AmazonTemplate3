#ifndef MAINWINDOW_H
#define MAINWINDOW_H

#include <QList>
#include <QMainWindow>
#include <functional>

QT_BEGIN_NAMESPACE
namespace Ui { class MainWindow; }
QT_END_NAMESPACE

class AbstractCli;

class MainWindow : public QMainWindow
{
    Q_OBJECT

public:
    MainWindow(QWidget *parent = nullptr);
    ~MainWindow();

private:
    struct TabSlot {
        QWidget *container = nullptr;
        std::function<QWidget *(QWidget *)> factory;
        bool loaded = false;
    };

    void _addLazyTab(const QString &title, std::function<QWidget *(QWidget *)> factory);
    void _ensureTabLoaded(int index);

    Ui::MainWindow       *ui;
    QList<AbstractCli *>  m_availableClis;
    QList<TabSlot>        m_tabs;
};

#endif // MAINWINDOW_H
