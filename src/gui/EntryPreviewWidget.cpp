/*
 *  Copyright (C) 2023 KeePassXC Team <team@keepassxc.org>
 *  Copyright (C) 2012 Felix Geyer <debfx@fobos.de>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 2 or (at your option)
 *  version 3 of the License.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "EntryPreviewWidget.h"
#include "ui_EntryPreviewWidget.h"

#include "Application.h"
#include "core/Clock.h"
#include "core/Config.h"
#include "core/Totp.h"
#include "gui/Font.h"
#include "gui/Icons.h"
#include "keeshare/KeeShare.h"
#include "keeshare/KeeShareSettings.h"

#include <QAbstractTextDocumentLayout>
#include <QGridLayout>
#include <QHeaderView>
#include <QLabel>
#include <QScrollArea>
#include <QScrollBar>
#include <QTabWidget>
#include <QTableView>
#include <QTreeView>
#include <QVBoxLayout>
#include <QtMath>
namespace
{
    constexpr int GeneralTabIndex = 0;
}

EntryPreviewWidget::EntryPreviewWidget(QWidget* parent)
    : QWidget(parent)
    , m_ui(new Ui::EntryPreviewWidget())
    , m_locked(false)
    , m_currentEntry(nullptr)
    , m_currentGroup(nullptr)
    , m_selectedTabEntry(0)
    , m_selectedTabGroup(0)
{
    m_ui->setupUi(this);

    // Entry
    m_ui->entryTotpButton->setIcon(icons()->icon("totp"));
    m_ui->entryCloseButton->setIcon(icons()->icon("arrow-collapse-down"));
    m_ui->toggleUsernameButton->setIcon(icons()->onOffIcon("password-show", true));
    m_ui->togglePasswordButton->setIcon(icons()->onOffIcon("password-show", true));
    m_ui->toggleEntryNotesButton->setIcon(icons()->onOffIcon("password-show", true));
    m_ui->toggleGroupNotesButton->setIcon(icons()->onOffIcon("password-show", true));

    m_ui->entryAttachmentsWidget->setReadOnly(true);
    m_ui->entryAttachmentsWidget->setButtonsVisible(false);

    // Match background of read-only text edit fields with the window
    m_ui->entryPasswordLabel->setBackgroundRole(QPalette::Window);
    m_ui->entryUsernameLabel->setBackgroundRole(QPalette::Window);
    m_ui->entryNotesTextEdit->setBackgroundRole(QPalette::Window);
    m_ui->groupNotesTextEdit->setBackgroundRole(QPalette::Window);
    // Align notes text with label text
    m_ui->entryNotesTextEdit->document()->setDocumentMargin(0);
    m_ui->groupNotesTextEdit->document()->setDocumentMargin(0);

    m_ui->entryTotpLabel->installEventFilter(this);

    connect(m_ui->entryTotpButton, SIGNAL(toggled(bool)), m_ui->entryTotp, SLOT(setVisible(bool)));
    connect(m_ui->entryCloseButton, SIGNAL(clicked()), SLOT(hide()));
    connect(m_ui->toggleUsernameButton, SIGNAL(clicked(bool)), SLOT(setUsernameVisible(bool)));
    connect(m_ui->togglePasswordButton, SIGNAL(clicked(bool)), SLOT(setPasswordVisible(bool)));
    connect(m_ui->toggleEntryNotesButton, SIGNAL(clicked(bool)), SLOT(setEntryNotesVisible(bool)));
    connect(m_ui->toggleGroupNotesButton, SIGNAL(clicked(bool)), SLOT(setGroupNotesVisible(bool)));
    connect(m_ui->entryTabWidget, SIGNAL(tabBarClicked(int)), SLOT(updateTabIndexes()), Qt::QueuedConnection);
    // Prevent the url from being focused after clicked to allow the Copy Password button to work properly
    connect(m_ui->entryUrlLabel, &QLabel::linkActivated, this, [this] {
        openEntryUrl();
        setFocus();
    });
    connect(&m_totpTimer, SIGNAL(timeout()), SLOT(updateTotpLabel()));

    connect(m_ui->entryAttributesTable, &QTableWidget::itemDoubleClicked, this, [this](QTableWidgetItem* item) {
        auto userData = item->data(Qt::UserRole);
        if (userData.isValid()) {
            emit copyTextRequested(userData.toString());
        }
    });

    // Revealing a protected attribute can change the row height
    connect(m_ui->entryAttributesTable->verticalHeader(), &QHeaderView::sectionResized, this, [this] {
        fitEntryAdvancedToContents();
    });

    connect(config(), &Config::changed, this, [this](Config::ConfigKey key) {
        if (key == Config::GUI_HidePreviewPanel) {
            setVisible(!config()->get(Config::GUI_HidePreviewPanel).toBool());
        } else if (key == Config::Security_HideTotpPreviewPanel) {
            m_ui->entryTotpButton->setChecked(!config()->get(Config::Security_HideTotpPreviewPanel).toBool());
        } else if (key == Config::GUI_PreviewShowSections) {
            applySectionsMode();
        }
        refresh();
    });

    // Group
    m_ui->groupCloseButton->setIcon(icons()->icon("dialog-close"));
    connect(m_ui->groupCloseButton, SIGNAL(clicked()), SLOT(hide()));
    connect(m_ui->groupTabWidget, SIGNAL(tabBarClicked(int)), SLOT(updateTabIndexes()), Qt::QueuedConnection);

    setFocusProxy(m_ui->entryTabWidget);

    initSectionsView(m_entrySections, m_ui->entryTabWidget);
    initSectionsView(m_groupSections, m_ui->groupTabWidget);
    applySectionsMode();
}

EntryPreviewWidget::~EntryPreviewWidget() = default;

bool EntryPreviewWidget::eventFilter(QObject* object, QEvent* event)
{
    if (object == m_ui->entryTotpLabel && event->type() == QEvent::MouseButtonDblClick) {
        if (m_currentEntry && m_currentEntry->hasTotp()) {
            emit copyTextRequested(m_currentEntry->totp());
            m_ui->entryTotpLabel->clearFocus();
            return true;
        }
    }
    return QWidget::eventFilter(object, event);
}

void EntryPreviewWidget::clear()
{
    hide();
    m_currentEntry = nullptr;
    m_currentGroup = nullptr;
    m_ui->entryAttachmentsWidget->unlinkAttachments();
}

void EntryPreviewWidget::setEntry(Entry* selectedEntry)
{
    if (m_currentEntry == selectedEntry) {
        return;
    }

    if (m_currentEntry) {
        disconnect(m_currentEntry, nullptr, this, nullptr);
    }
    if (m_currentGroup) {
        disconnect(m_currentGroup, nullptr, this, nullptr);
    }

    m_currentEntry = selectedEntry;
    m_currentGroup = nullptr;

    if (!m_currentEntry) {
        hide();
        return;
    }

    connect(m_currentEntry, &Entry::modified, this, &EntryPreviewWidget::refresh);
    refresh();

    if (m_currentEntry->hasTotp()) {
        m_ui->entryTotpButton->setChecked(!config()->get(Config::Security_HideTotpPreviewPanel).toBool());
    }
}

void EntryPreviewWidget::setGroup(Group* selectedGroup)
{
    if (m_currentGroup == selectedGroup) {
        return;
    }

    if (m_currentEntry) {
        disconnect(m_currentEntry, nullptr, this, nullptr);
    }
    if (m_currentGroup) {
        disconnect(m_currentGroup, nullptr, this, nullptr);
    }

    m_currentEntry = nullptr;
    m_currentGroup = selectedGroup;

    if (!m_currentGroup) {
        hide();
        return;
    }

    connect(m_currentGroup, &Group::modified, this, &EntryPreviewWidget::refresh);
    refresh();
}

void EntryPreviewWidget::refresh()
{
    if (m_currentEntry) {
        updateEntryHeaderLine();
        updateEntryTotp();
        updateEntryGeneralTab();
        updateEntryAdvancedTab();
        updateEntryAutotypeTab();

        setVisible(!config()->get(Config::GUI_HidePreviewPanel).toBool());

        m_ui->stackedWidget->setCurrentWidget(m_ui->pageEntry);
        if (!m_entrySections.active) {
            const int tabIndex =
                m_ui->entryTabWidget->isTabEnabled(m_selectedTabEntry) ? m_selectedTabEntry : GeneralTabIndex;
            Q_ASSERT(m_ui->entryTabWidget->isTabEnabled(GeneralTabIndex));
            m_ui->entryTabWidget->setCurrentIndex(tabIndex);
        }
    } else if (m_currentGroup) {
        updateGroupHeaderLine();
        updateGroupGeneralTab();
        updateGroupSharingTab();

        setVisible(!config()->get(Config::GUI_HidePreviewPanel).toBool());

        m_ui->stackedWidget->setCurrentWidget(m_ui->pageGroup);
        if (!m_groupSections.active) {
            const int tabIndex =
                m_ui->groupTabWidget->isTabEnabled(m_selectedTabGroup) ? m_selectedTabGroup : GeneralTabIndex;
            Q_ASSERT(m_ui->groupTabWidget->isTabEnabled(GeneralTabIndex));
            m_ui->groupTabWidget->setCurrentIndex(tabIndex);
        }
    } else {
        hide();
    }
}

void EntryPreviewWidget::setDatabaseMode(DatabaseWidget::Mode mode)
{
    m_locked = mode == DatabaseWidget::Mode::LockedMode;
    if (m_locked) {
        return;
    }

    if (mode == DatabaseWidget::Mode::ViewMode) {
        if (m_currentGroup && m_ui->stackedWidget->currentWidget() == m_ui->pageGroup) {
            setGroup(m_currentGroup);
        } else if (m_currentEntry) {
            setEntry(m_currentEntry);
        } else {
            hide();
        }
    }
}

void EntryPreviewWidget::updateEntryHeaderLine()
{
    Q_ASSERT(m_currentEntry);
    const QString title = m_currentEntry->resolveMultiplePlaceholders(m_currentEntry->title());
    m_ui->entryTitleLabel->setRawText(hierarchy(m_currentEntry->group(), title));
    m_ui->entryIcon->setPixmap(Icons::entryIconPixmap(m_currentEntry, IconSize::Large));
}

void EntryPreviewWidget::updateEntryTotp()
{
    Q_ASSERT(m_currentEntry);
    const bool hasTotp = m_currentEntry->hasTotp();
    m_ui->entryTotpButton->setVisible(hasTotp);

    if (hasTotp) {
        m_totpTimer.start(1000);
        m_ui->entryTotpProgress->setMaximum(m_currentEntry->totpSettings()->step);
        updateTotpLabel();
        m_ui->entryTotp->setVisible(m_ui->entryTotpButton->isChecked());
    } else {
        m_ui->entryTotp->hide();
        m_ui->entryTotpButton->setChecked(false);
        m_ui->entryTotpLabel->clear();
        m_totpTimer.stop();
    }
}

void EntryPreviewWidget::setUsernameVisible(bool state)
{
    if (state) {
        auto username = m_currentEntry->resolveMultiplePlaceholders(m_currentEntry->username());
        m_ui->entryUsernameLabel->setText(username);
        m_ui->entryUsernameLabel->setFont(Font::defaultFont());
        m_ui->entryUsernameLabel->setCursorPosition(0);
    } else {
        m_ui->entryUsernameLabel->setText(QString("\u25cf").repeated(6));
        m_ui->entryUsernameLabel->setFont(Font::fixedFont());
    }

    m_ui->toggleUsernameButton->setIcon(icons()->onOffIcon("password-show", state));
}

void EntryPreviewWidget::setPasswordVisible(bool state)
{
    m_ui->entryPasswordLabel->setFont(Font::fixedFont());

    const QString password = m_currentEntry->resolveMultiplePlaceholders(m_currentEntry->password());
    if (state) {
        if (config()->get(Config::GUI_ColorPasswords).toBool()) {
            // Show the password in color
            // clang-format off
            QString html;
            const auto dark = kpxcApp->isDarkTheme();
            for (const auto c : password) {
                const auto color = c.isDigit()   ? (dark ? "lightblue" : "blue")
                                   : c.isUpper() ? (dark ? "lightgreen" : "darkgreen")
                                   : c.isLower() ? (dark ? "yellow" : "red")
                                                 : (dark ? "white" : "black");
                html += "<span style=\"color: " + QString(color) + ";\">" + QString(c).toHtmlEscaped() + "</span>";
            }
            // clang-format on
            m_ui->entryPasswordLabel->setTextFormat(Qt::RichText);
            m_ui->entryPasswordLabel->setText(html);
        } else {
            // No color
            m_ui->entryPasswordLabel->setTextFormat(Qt::PlainText);
            m_ui->entryPasswordLabel->setText(password);
        }
    } else if (password.isEmpty() && !config()->get(Config::Security_PasswordEmptyPlaceholder).toBool()) {
        m_ui->entryPasswordLabel->setText("");
    } else {
        m_ui->entryPasswordLabel->setText(QString("\u25cf").repeated(6));
    }

    m_ui->passwordScrollArea->setMaximumHeight(m_ui->entryPasswordLabel->sizeHint().height()
                                               + m_ui->passwordScrollArea->horizontalScrollBar()->sizeHint().height());

    m_ui->togglePasswordButton->setIcon(icons()->onOffIcon("password-show", state));
}

void EntryPreviewWidget::setEntryNotesVisible(bool state)
{
    setNotesVisible(
        m_ui->entryNotesTextEdit, m_currentEntry->resolveMultiplePlaceholders(m_currentEntry->notes()), state);
    m_ui->toggleEntryNotesButton->setIcon(icons()->onOffIcon("password-show", state));
}

void EntryPreviewWidget::setGroupNotesVisible(bool state)
{
    setNotesVisible(m_ui->groupNotesTextEdit, m_currentGroup->notes(), state);
    m_ui->toggleGroupNotesButton->setIcon(icons()->onOffIcon("password-show", state));
}

void EntryPreviewWidget::setNotesVisible(QTextEdit* notesWidget, const QString& notes, bool state)
{
    if (state) {
        notesWidget->setPlainText(notes);
        notesWidget->moveCursor(QTextCursor::Start);
        notesWidget->ensureCursorVisible();
    } else {
        if (!notes.isEmpty()) {
            notesWidget->setPlainText(QString("\u25cf").repeated(6));
        } else {
            notesWidget->setPlainText("");
        }
    }
}

void EntryPreviewWidget::updateEntryGeneralTab()
{
    Q_ASSERT(m_currentEntry);

    if (config()->get(Config::GUI_HideUsernames).toBool()) {
        setUsernameVisible(false);
        // Show the username toggle button
        m_ui->toggleUsernameButton->setVisible(!m_currentEntry->username().isEmpty());
        m_ui->toggleUsernameButton->setChecked(false);
    } else {
        setUsernameVisible(true);
        m_ui->toggleUsernameButton->setVisible(false);
    }

    if (config()->get(Config::Security_HidePasswordPreviewPanel).toBool()) {
        // Hide password
        setPasswordVisible(false);
        // Show the password toggle button if there are dots in the label
        m_ui->togglePasswordButton->setVisible(!m_currentEntry->password().isEmpty());
        m_ui->togglePasswordButton->setChecked(false);
    } else {
        // Show password
        setPasswordVisible(true);
        m_ui->togglePasswordButton->setVisible(false);
    }

    auto hasNotes = !m_currentEntry->notes().isEmpty();
    auto hideNotes = config()->get(Config::Security_HideNotes).toBool();

    setEntryNotesVisible(hasNotes && !hideNotes);
    m_ui->toggleEntryNotesButton->setVisible(hasNotes && hideNotes
                                             && !m_ui->entryNotesTextEdit->toPlainText().isEmpty());
    m_ui->toggleEntryNotesButton->setChecked(false);

    if (config()->get(Config::GUI_MonospaceNotes).toBool()) {
        m_ui->entryNotesTextEdit->setFont(Font::fixedFont());
    } else {
        m_ui->entryNotesTextEdit->setFont(Font::defaultFont());
    }

    m_ui->entryNotesTextEdit->setTabStopDistance(
        QFontMetrics(m_ui->entryNotesTextEdit->font()).horizontalAdvance(QString(4, ' ')));

    m_ui->entryUrlLabel->setRawText(m_currentEntry->displayUrl().toHtmlEscaped());
    const QString url = m_currentEntry->url();
    if (!url.isEmpty()) {
        // URL is well formed and can be opened in a browser
        m_ui->entryUrlLabel->setUrl(m_currentEntry->resolveMultiplePlaceholders(url));
        m_ui->entryUrlLabel->setCursor(Qt::PointingHandCursor);
        m_ui->entryUrlLabel->setOpenExternalLinks(false);
    } else {
        m_ui->entryUrlLabel->setUrl({});
        m_ui->entryUrlLabel->setCursor(Qt::ArrowCursor);
    }

    const TimeInfo entryTime = m_currentEntry->timeInfo();
    const QString expires = entryTime.expires() ? Clock::toString(entryTime.expiryTime().toLocalTime()) : tr("Never");
    m_ui->entryExpirationLabel->setText(expires);
    m_ui->entryTagsList->tags(m_currentEntry->tagList());
    m_ui->entryTagsList->setReadOnly(true);
}

void EntryPreviewWidget::updateEntryAdvancedTab()
{
    Q_ASSERT(m_currentEntry);
    m_ui->entryAttributesTable->clear();

    const EntryAttributes* attributes = m_currentEntry->attributes();
    const QStringList customAttributes = attributes->customKeys();
    const bool hasAttributes = !customAttributes.isEmpty();
    const bool hasAttachments = !m_currentEntry->attachments()->isEmpty();
    m_ui->entryAttributesTable->setRowCount(customAttributes.size());
    m_ui->entryAttributesTable->setColumnCount(3);

    setTabEnabled(m_ui->entryTabWidget, m_ui->entryAdvancedTab, hasAttributes || hasAttachments);
    if (hasAttributes) {
        auto i = 0;
        QFont font;
        font.setBold(true);
        for (const QString& key : customAttributes) {
            m_ui->entryAttributesTable->setItem(i, 0, new QTableWidgetItem(key));
            m_ui->entryAttributesTable->item(i, 0)->setFont(font);
            m_ui->entryAttributesTable->item(i, 0)->setTextAlignment(Qt::AlignTop | Qt::AlignLeft);

            auto value = m_currentEntry->resolveMultiplePlaceholders(attributes->value(key));

            if (attributes->isProtected(key)) {
                // only show the reveal button on protected attributes
                auto button = new QToolButton();
                button->setCheckable(true);
                button->setChecked(false);
                button->setIcon(icons()->onOffIcon("password-show", false));
                button->setProperty("row", i);
                button->setIconSize({12, 12});
                connect(button, &QToolButton::clicked, this, [this](bool state) {
                    auto btn = qobject_cast<QToolButton*>(sender());
                    btn->setIcon(icons()->onOffIcon("password-show", state));
                    auto item = m_ui->entryAttributesTable->item(btn->property("row").toInt(), 2);
                    if (state) {
                        item->setText(item->data(Qt::UserRole).toString());
                    } else {
                        item->setText(QString("\u25cf").repeated(6));
                    }
                    // Maintain button height while showing contents of cell
                    auto size = btn->size();
                    m_ui->entryAttributesTable->resizeRowToContents(item->row());
                    btn->setFixedSize(size);
                });

                m_ui->entryAttributesTable->setCellWidget(i, 1, button);
                m_ui->entryAttributesTable->setItem(i, 2, new QTableWidgetItem(QString("\u25cf").repeated(6)));
            } else {
                m_ui->entryAttributesTable->setItem(i, 2, new QTableWidgetItem(value));
            }

            m_ui->entryAttributesTable->item(i, 2)->setData(Qt::UserRole, value);
            m_ui->entryAttributesTable->item(i, 2)->setToolTip(tr("Double click to copy value"));
            m_ui->entryAttributesTable->item(i, 2)->setTextAlignment(Qt::AlignTop | Qt::AlignLeft);

            ++i;
        }
    }

    m_ui->entryAttributesTable->horizontalHeader()->setStretchLastSection(true);
    m_ui->entryAttributesTable->resizeColumnsToContents();
    m_ui->entryAttributesTable->resizeRowsToContents();
    m_ui->entryAttachmentsWidget->linkAttachments(m_currentEntry->attachments());
    fitEntryAdvancedToContents();
}

void EntryPreviewWidget::updateEntryAutotypeTab()
{
    Q_ASSERT(m_currentEntry);

    m_ui->entrySequenceLabel->setText(m_currentEntry->effectiveAutoTypeSequence());
    m_ui->entryAutotypeTree->clear();
    QList<QTreeWidgetItem*> items;
    const AutoTypeAssociations* autotypeAssociations = m_currentEntry->autoTypeAssociations();
    const auto associations = autotypeAssociations->getAll();
    for (const auto& assoc : associations) {
        const QString sequence =
            assoc.sequence.isEmpty() ? m_currentEntry->effectiveAutoTypeSequence() : assoc.sequence;
        items.append(new QTreeWidgetItem(m_ui->entryAutotypeTree, {assoc.window, sequence}));
    }

    m_ui->entryAutotypeTree->addTopLevelItems(items);
    fitEntryAutotypeToContents();
    setTabEnabled(m_ui->entryTabWidget,
                  m_ui->entryAutotypeTab,
                  m_currentEntry->autoTypeEnabled() && m_currentEntry->groupAutoTypeEnabled());
}

void EntryPreviewWidget::updateGroupHeaderLine()
{
    Q_ASSERT(m_currentGroup);
    m_ui->groupTitleLabel->setRawText(hierarchy(m_currentGroup, {}));
    m_ui->groupIcon->setPixmap(Icons::groupIconPixmap(m_currentGroup, IconSize::Large));
}

void EntryPreviewWidget::updateGroupGeneralTab()
{
    Q_ASSERT(m_currentGroup);
    const QString searchingText = m_currentGroup->resolveSearchingEnabled() ? tr("Enabled") : tr("Disabled");
    m_ui->groupSearchingLabel->setText(searchingText);

    const QString autotypeText = m_currentGroup->resolveAutoTypeEnabled() ? tr("Enabled") : tr("Disabled");
    m_ui->groupAutotypeLabel->setText(autotypeText);

    const TimeInfo groupTime = m_currentGroup->timeInfo();
    const QString expiresText =
        groupTime.expires() ? Clock::toString(groupTime.expiryTime().toLocalTime()) : tr("Never");
    m_ui->groupExpirationLabel->setText(expiresText);

    if (config()->get(Config::Security_HideNotes).toBool()) {
        setGroupNotesVisible(false);
        m_ui->toggleGroupNotesButton->setVisible(!m_ui->groupNotesTextEdit->toPlainText().isEmpty());
        m_ui->toggleGroupNotesButton->setChecked(false);
    } else {
        setGroupNotesVisible(true);
        m_ui->toggleGroupNotesButton->setVisible(false);
    }

    if (config()->get(Config::GUI_MonospaceNotes).toBool()) {
        m_ui->groupNotesTextEdit->setFont(Font::fixedFont());
    } else {
        m_ui->groupNotesTextEdit->setFont(Font::defaultFont());
    }
}

void EntryPreviewWidget::updateGroupSharingTab()
{
    Q_ASSERT(m_currentGroup);
    setTabEnabled(m_ui->groupTabWidget, m_ui->groupShareTab, KeeShare::isShared(m_currentGroup));
    auto reference = KeeShare::referenceOf(m_currentGroup);
    m_ui->groupShareTypeLabel->setText(KeeShare::referenceTypeLabel(reference));
    m_ui->groupSharePathLabel->setText(reference.path);
}

void EntryPreviewWidget::updateTotpLabel()
{
    if (!m_locked && m_currentEntry && m_currentEntry->hasTotp()) {
        bool isValid = false;
        auto totpCode = m_currentEntry->totp(&isValid);
        if (isValid) {
            totpCode.insert(totpCode.size() / 2, " ");

            auto step = m_currentEntry->totpSettings()->step;
            auto timeleft = step - (Clock::currentSecondsSinceEpoch() % step);
            m_ui->entryTotpProgress->setValue(timeleft);
            m_ui->entryTotpProgress->update();
        } else {
            m_totpTimer.stop();
        }

        m_ui->entryTotpProgress->setVisible(isValid);
        m_ui->entryTotpLabel->setText(totpCode);
    } else {
        m_ui->entryTotp->setVisible(false);
        m_totpTimer.stop();
    }
}

void EntryPreviewWidget::updateTabIndexes()
{
    if (!m_entrySections.active) {
        m_selectedTabEntry = m_ui->entryTabWidget->currentIndex();
    }
    if (!m_groupSections.active) {
        m_selectedTabGroup = m_ui->groupTabWidget->currentIndex();
    }
}

void EntryPreviewWidget::openEntryUrl()
{
    if (m_currentEntry) {
        emit entryUrlActivated(m_currentEntry);
    }
}

void EntryPreviewWidget::setTabEnabled(QTabWidget* tabWidget, QWidget* widget, bool enabled)
{
    auto& view = tabWidget == m_entrySections.tabWidget ? m_entrySections : m_groupSections;
    for (auto& section : view.sections) {
        if (section.page == widget) {
            section.enabled = enabled;
            break;
        }
    }
    if (view.active) {
        setSectionsMode(view, true);
        return;
    }

    const int tabIndex = tabWidget->indexOf(widget);
    Q_ASSERT(tabIndex != -1);
    tabWidget->setTabEnabled(tabIndex, enabled);
}

void EntryPreviewWidget::initSectionsView(SectionsView& view, QTabWidget* tabWidget)
{
    view.tabWidget = tabWidget;
    for (int i = 0; i < tabWidget->count(); ++i) {
        view.sections.append(
            {tabWidget->widget(i), tabWidget->tabText(i), tabWidget->isTabEnabled(i), nullptr, nullptr});
    }

    auto* container = new QWidget();
    view.layout = new QVBoxLayout(container);
    view.layout->addStretch(1);

    view.scrollArea = new QScrollArea(tabWidget->parentWidget());
    view.scrollArea->setObjectName(tabWidget->objectName() + "Sections");
    view.scrollArea->setFrameShape(QFrame::NoFrame);
    view.scrollArea->setWidgetResizable(true);
    view.scrollArea->setWidget(container);
    view.scrollArea->hide();

    // Place the sections right next to the tab widget so they take its place when shown
    auto* parentLayout = qobject_cast<QBoxLayout*>(tabWidget->parentWidget()->layout());
    Q_ASSERT(parentLayout);
    parentLayout->insertWidget(parentLayout->indexOf(tabWidget) + 1, view.scrollArea);
}

void EntryPreviewWidget::setSectionsMode(SectionsView& view, bool enabled)
{
    if (enabled) {
        if (!view.active) {
            // Take the pages out of the tab widget and stack them with headings
            view.tabWidget->clear();
            int index = 0;
            for (auto& section : view.sections) {
                section.heading = new QLabel(section.title);
                section.heading->setObjectName(section.page->objectName() + "Heading");
                auto font = section.heading->font();
                font.setBold(true);
                section.heading->setFont(font);
                section.separator = new QFrame();
                section.separator->setFrameShape(QFrame::HLine);
                section.separator->setFrameShadow(QFrame::Sunken);
                view.layout->insertWidget(index++, section.heading);
                view.layout->insertWidget(index++, section.separator);
                view.layout->insertWidget(index++, section.page);
                fitTextEditsToContents(section.page, true);
            }
            view.tabWidget->hide();
            view.scrollArea->show();
            if (&view == &m_entrySections) {
                setFocusProxy(view.scrollArea);
            }
            view.active = true;
        }

        // Empty sections keep a disabled heading, like disabled tabs
        for (const auto& section : view.sections) {
            section.heading->setEnabled(section.enabled);
            section.page->setEnabled(section.enabled);
            section.page->setVisible(section.enabled);
        }
    } else if (view.active) {
        for (auto& section : view.sections) {
            view.layout->removeWidget(section.page);
            fitTextEditsToContents(section.page, false);
            delete section.heading;
            delete section.separator;
            section.heading = nullptr;
            section.separator = nullptr;
            const int tabIndex = view.tabWidget->addTab(section.page, section.title);
            view.tabWidget->setTabEnabled(tabIndex, section.enabled);
        }
        view.tabWidget->setCurrentIndex(GeneralTabIndex);
        view.scrollArea->hide();
        view.tabWidget->show();
        if (&view == &m_entrySections) {
            setFocusProxy(view.tabWidget);
        }
        view.active = false;
    }
}

void EntryPreviewWidget::fitTextEditsToContents(QWidget* page, bool enabled)
{
    // Text edits have no scroll area of their own in sections mode, so show their whole content
    for (auto* textEdit : page->findChildren<QTextEdit*>()) {
        auto* documentLayout = textEdit->document()->documentLayout();
        if (enabled) {
            auto fitHeight = [textEdit](const QSizeF& size) {
                textEdit->setFixedHeight(qCeil(size.height()) + 2 * textEdit->frameWidth());
            };
            connect(documentLayout, &QAbstractTextDocumentLayout::documentSizeChanged, textEdit, fitHeight);
            fitHeight(textEdit->document()->size());
        } else {
            disconnect(documentLayout, &QAbstractTextDocumentLayout::documentSizeChanged, textEdit, nullptr);
            textEdit->setMinimumHeight(0);
            textEdit->setMaximumHeight(QWIDGETSIZE_MAX);
        }
    }
}

QLayoutItem* EntryPreviewWidget::gridItem(QGridLayout* grid, const QObject* object)
{
    for (int i = 0; i < grid->count(); ++i) {
        auto* item = grid->itemAt(i);
        if (item->widget() == object || item->layout() == object) {
            return item;
        }
    }
    Q_ASSERT(false);
    return nullptr;
}

// Moves the given grid items to their target positions and returns their previous positions
QList<EntryPreviewWidget::GridItemPosition> EntryPreviewWidget::moveGridItems(QGridLayout* grid,
                                                                              const QList<GridItemPosition>& targets)
{
    QList<GridItemPosition> previous;
    for (const auto& target : targets) {
        const int index = grid->indexOf(target.item);
        GridItemPosition position{target.item, 0, 0, 0, 0};
        grid->getItemPosition(index, &position.row, &position.column, &position.rowSpan, &position.columnSpan);
        previous.append(position);
        grid->takeAt(index);
    }

    for (const auto& target : targets) {
        if (auto* layout = target.item->layout()) {
            grid->addLayout(layout, target.row, target.column, target.rowSpan, target.columnSpan, layout->alignment());
        } else {
            grid->addItem(
                target.item, target.row, target.column, target.rowSpan, target.columnSpan, target.item->alignment());
        }
    }
    return previous;
}

void EntryPreviewWidget::setEntryListLayout(bool enabled)
{
    // In sections mode the right hand column of the General and Advanced pages is moved below the left one
    auto* general = qobject_cast<QGridLayout*>(m_ui->entryGeneralWidget->layout());
    auto* advanced = qobject_cast<QGridLayout*>(m_ui->entryAdvancedTab->layout());
    Q_ASSERT(general && advanced);

    if (enabled && m_generalGridRestore.isEmpty()) {
        m_generalGridRestore = moveGridItems(general,
                                             {{gridItem(general, m_ui->entryUrlTitleLabel), 2, 0, 1, 1},
                                              {gridItem(general, m_ui->entryUrlLabel), 2, 1, 1, 2},
                                              {gridItem(general, m_ui->entryExpirationTitleLabel), 3, 0, 1, 1},
                                              {gridItem(general, m_ui->entryExpirationLabel), 3, 1, 1, 2},
                                              {gridItem(general, m_ui->entryTagsTitleLabel), 4, 0, 1, 1},
                                              {gridItem(general, m_ui->entryTagsList), 4, 1, 1, 5},
                                              {gridItem(general, m_ui->entryNotesTitleLabel), 5, 0, 1, 1},
                                              {gridItem(general, m_ui->horizontalLayout_3), 5, 1, 1, 5}});
        general->setRowStretch(3, 0);
        general->setRowStretch(5, 1);
        // The URL column is empty now, so give all the width to the values
        general->setColumnStretch(5, 0);
        m_advancedGridRestore = moveGridItems(advanced,
                                              {{gridItem(advanced, m_ui->attachmentsTitleLabel), 2, 0, 1, 1},
                                               {gridItem(advanced, m_ui->entryAttachmentsWidget), 3, 0, 1, 1}});
    } else if (!enabled && !m_generalGridRestore.isEmpty()) {
        moveGridItems(general, m_generalGridRestore);
        m_generalGridRestore.clear();
        general->setRowStretch(5, 0);
        general->setRowStretch(3, 1);
        general->setColumnStretch(5, 1);
        moveGridItems(advanced, m_advancedGridRestore);
        m_advancedGridRestore.clear();
    }
    fitEntryAdvancedToContents();
    fitEntryAutotypeToContents();
}

int EntryPreviewWidget::itemViewContentsHeight(const QAbstractItemView* view)
{
    // Height that shows the header and all rows of the view without scrolling
    int height = 2 * view->frameWidth();
    const QHeaderView* header = nullptr;
    if (auto* table = qobject_cast<const QTableView*>(view)) {
        header = table->horizontalHeader();
        height += table->verticalHeader()->length();
    } else if (auto* tree = qobject_cast<const QTreeView*>(view)) {
        header = tree->header();
        const int rows = view->model() ? view->model()->rowCount(view->rootIndex()) : 0;
        for (int row = 0; row < rows; ++row) {
            height += view->sizeHintForRow(row);
        }
    }
    if (header && !header->isHidden()) {
        height += header->sizeHint().height();
    }
    return height;
}

void EntryPreviewWidget::setFitHeight(QWidget* widget, int height)
{
    if (height < 0) {
        widget->setMinimumHeight(0);
        widget->setMaximumHeight(QWIDGETSIZE_MAX);
    } else {
        widget->setFixedHeight(height);
    }
}

void EntryPreviewWidget::fitEntryAdvancedToContents()
{
    // In sections mode empty parts are hidden and the tables only take the height of their rows
    const bool active = m_entrySections.active;
    auto* attributesTable = m_ui->entryAttributesTable;
    const bool showAttributes = !active || attributesTable->rowCount() > 0;
    m_ui->attributesTitleLabel->setVisible(showAttributes);
    attributesTable->setVisible(showAttributes);
    setFitHeight(attributesTable, active ? itemViewContentsHeight(attributesTable) : -1);

    auto* attachments = m_ui->entryAttachmentsWidget;
    auto* attachmentsView = attachments->findChild<QTableView*>("attachmentsView");
    auto* attachmentsActions = attachments->findChild<QWidget*>("actionsWidget");
    Q_ASSERT(attachmentsView && attachmentsActions);
    const bool showAttachments = !active || (attachmentsView->model() && attachmentsView->model()->rowCount() > 0);
    m_ui->attachmentsTitleLabel->setVisible(showAttachments);
    attachments->setVisible(showAttachments);
    setFitHeight(attachments,
                 active ? qMax(itemViewContentsHeight(attachmentsView), attachmentsActions->sizeHint().height()) : -1);
}

void EntryPreviewWidget::fitEntryAutotypeToContents()
{
    const bool active = m_entrySections.active;
    auto* tree = m_ui->entryAutotypeTree;
    tree->setVisible(!active || tree->topLevelItemCount() > 0);
    setFitHeight(tree, active ? itemViewContentsHeight(tree) : -1);
    // All rows fit and the last column stretches, but the tree still shows scroll bars when they fill it exactly
    const auto scrollBarPolicy = active ? Qt::ScrollBarAlwaysOff : Qt::ScrollBarAsNeeded;
    tree->setVerticalScrollBarPolicy(scrollBarPolicy);
    tree->setHorizontalScrollBarPolicy(scrollBarPolicy);
}

void EntryPreviewWidget::applySectionsMode()
{
    const bool enabled = config()->get(Config::GUI_PreviewShowSections).toBool();
    setSectionsMode(m_entrySections, enabled);
    setSectionsMode(m_groupSections, enabled);
    setEntryListLayout(enabled);
}

QString EntryPreviewWidget::hierarchy(const Group* group, const QString& title)
{
    if (group) {
        QString groupList = QString("%1").arg(group->hierarchy().join(" / "));
        return title.isEmpty() ? groupList : QString("%1 / %2").arg(groupList, title);
    }
    return {};
}
