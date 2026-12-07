#ifndef DIALOGATTRIBUTES_H
#define DIALOGATTRIBUTES_H

#include <QDialog>
#include <QHash>
#include <QMap>
#include <QStringList>

#include <QCoro/QCoroCore>

#include "fillers/FillerSelectable.h"

namespace Ui {
class DialogAttributes;
}

class TemplateFiller;
class AbstractCli;

class DialogAttributes : public QDialog
{
    Q_OBJECT

public:
    explicit DialogAttributes(TemplateFiller *templateFiller, QWidget *parent = nullptr);
    ~DialogAttributes();
    static QCoro::Task<bool> editAttributes(TemplateFiller *templateFiller,
                                            const QString &title,
                                            const QString &message,
                                            const FillerSelectable::MissingValueInfo &info);

    // CLI used to suggest a fix before the manual dialog (nullptr = no suggestion).
    // Set by PaneGenTemplate's CLI combo box.
    static void setSuggestionCli(AbstractCli *cli);
    static AbstractCli *suggestionCli();

    // Ranks available fallback "COUNTRY|LANG" sources for a set of unresolved attributes
    // belonging to (targetCountry, targetLang): highest attribute coverage first, then
    // matching language, then UK/EN -> FR/FR -> COM/EN -> DE/DE, then alphabetical.
    static QStringList rankFallbackLocales(
            const QString &targetCountry,
            const QString &targetLang,
            const QStringList &targetAttributes,
            const QMap<QString, QHash<QString, QStringList>> &availableByLocale);

public slots:
    void missingPossibleAdd();
    void missingPossibleRemove();
    void missingPossibleFillTodo();
    void replaceAdd();
    void replaceRemove();
    void equivalentRemove();
    void flagsAdd();

private:
    static AbstractCli *SUGGESTION_CLI;
    Ui::DialogAttributes *ui;
    TemplateFiller *m_templateFiller;
    QCoro::Task<void> m_taskFillTodo;
    bool m_fillingTodo = false;
    void _connectSlots();
    void _setupReplacedDelegate();
    QCoro::Task<void> _fillMissingPossibleTodoAsync();
};

#endif // DIALOGATTRIBUTES_H
