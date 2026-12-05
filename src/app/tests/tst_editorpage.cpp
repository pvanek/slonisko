// SPDX-FileCopyrightText: 2026 Petr Vanek
// SPDX-License-Identifier: GPL-3.0-or-later

#include "BrowserModel.h"
#include "ConnectionBrowser.h"
#include "MainWindow.h"
#include "ResultPage.h"
#include "DependencyView.h"
#include "EditorPage.h"
#include "ErdView.h"
#include <QGraphicsScene>
#include "ObjectPage.h"
#include "PlanView.h"
#include "ResultModel.h"
#include "ResultPanel.h"
#include "ResultTextView.h"
#include "ResultView.h"
#include "catalog/ErdExport.h"
#include "catalog/Export.h"
#include "SearchBar.h"
#include "Session.h"
#include "SqlEditor.h"
#include "TestServer.h"
#include "config/PasswordStore.h"
#include "config/ProfileStore.h"

#include <QApplication>
#include <QComboBox>
#include <QSplitter>
#include <QTabBar>
#include <QToolButton>
#include <QTreeView>
#include <QTreeWidget>
#include <QTableView>
#include <QTabWidget>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QClipboard>
#include <QMenu>
#include <QGuiApplication>
#include <QItemSelectionModel>
#include <QHeaderView>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QLabel>
#include <QLineEdit>
#include <QSettings>
#include <QSignalSpy>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>

#include <memory>

using namespace slonisko;

class TestEditorPage : public QObject
{
    Q_OBJECT

private Q_SLOTS:
    void initTestCase()
    {
        m_server = TestServer::find();
        if (!m_server)
            QSKIP("No test server: run through ctest with Docker, or set SLONISKO_TEST_CONNINFO");
        m_settings.emplace(m_dir.filePath(QStringLiteral("s.ini")), QSettings::IniFormat);
        m_browser = std::make_unique<ConnectionBrowser>(*m_settings, false);
        m_session = std::make_unique<Session>(m_server->profile,
                                              Session::Credentials {m_server->password, {}});
        m_session->open();
        QTRY_COMPARE(m_session->state(), Session::State::Connected);
    }

    void init()
    {
        m_tab = std::make_unique<EditorPage>(m_browser.get(), QStringLiteral("Script"));
        m_tab->setSession(m_session.get());
        QTRY_COMPARE(m_tab->connection()->state(), pg::Connection::State::Ready);
        QVERIFY(m_tab->title().contains(QLatin1String("Test")));
    }

    void cleanup() { m_tab.reset(); }

    void runsCurrentStatement()
    {
        setText("SELECT 1;\nSELECT g, 'x' AS t FROM generate_series(1, 3) g;\n");
        cursorAt("generate_series");
        runAndWait();
        QCOMPARE(model()->rowCount(), 3);
        QCOMPARE(model()->columnCount(), 2);
        QCOMPARE(model()->headerData(1, Qt::Horizontal).toString(), QStringLiteral("t"));
        QVERIFY2(messages().contains(QLatin1String(": 3 row(s)")), qPrintable(messages()));
    }

    void runsSelection()
    {
        setText(
            "CREATE TEMP TABLE sel (a int); INSERT INTO sel VALUES (1), (2); SELECT * FROM sel;");
        m_tab->editor()->selectAll();
        runAndWait();
        QCOMPARE(model()->rowCount(), 2);
        QVERIFY(messages().contains(QLatin1String("INSERT 0 2")));
    }

    // The editor's context menu runs, explains and searches too.
    void contextMenu()
    {
        setText("SELECT 1;\nSELECT g FROM generate_series(1, 3) g;\n");
        cursorAt("generate_series");
        std::unique_ptr<QMenu> menu(m_tab->editor()->createContextMenu());
        QStringList texts;
        for (QAction *a : menu->actions())
            texts << a->text().remove(QLatin1Char('&'));
        const auto run = texts.indexOf(QStringLiteral("Run Statement"));
        QVERIFY2(run > 0, qPrintable(texts.join(QLatin1Char('|'))));
        QVERIFY(menu->actions().at(run - 1)->isSeparator());
        QCOMPARE(
            texts.mid(run),
            (QStringList {QStringLiteral("Run Statement"), QStringLiteral("Explain"),
                          QStringLiteral("Explain Analyze"), QStringLiteral("Cancel"), QString(),
                          QStringLiteral("Find…"), QStringLiteral("Find and Replace…")}));
        QVERIFY(menu->actions().at(run + 4)->isSeparator());
        QVERIFY(!menu->actions().at(run + 3)->isEnabled()); // Nothing to cancel.

        menu->actions().at(run)->trigger();
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));
        QCOMPARE(model()->rowCount(), 3);
    }

    void errorIsMarked()
    {
        // Non-ASCII before the error: PostgreSQL counts characters, the editor bytes.
        setText("SELECT 1;\nSELECT 'žluťoučký', nope FROM (SELECT 1) s;");
        cursorAt("nope");
        runAndWait();
        const qsizetype pos = find("nope");
        QVERIFY(m_tab->editor()->hasErrorAt(pos));
        QVERIFY(!m_tab->editor()->hasErrorAt(pos - 2));
        QVERIFY(messages().contains(QLatin1String("nope")));
    }

    void errorStopsTheRest()
    {
        setText("SELECT 1/0; SELECT 'never';");
        m_tab->editor()->selectAll();
        runAndWait();
        QVERIFY(messages().contains(QLatin1String("division by zero")));
        QVERIFY(!messages().contains(QLatin1String("never")));
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_IDLE);
    }

    // The last outcome goes as soon as a statement starts, so a long one
    // that returns nothing shows it is running.
    void runningStatement()
    {
        setText("SELECT 1;");
        runAndWait();
        QCOMPARE(model()->rowCount(), 1);

        setText("DO $$ BEGIN PERFORM pg_sleep(1); END $$;");
        m_tab->run();
        ResultView *view = m_tab->resultPanel()->results();
        QVERIFY(view->isRunning());
        QVERIFY(!view->showsRows());
        QCOMPARE(model()->rowCount(), 0);
        QCOMPARE(view->message(), QStringLiteral("Running statement…"));

        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));
        QVERIFY(!view->isRunning());
        QVERIFY2(view->message().startsWith(QLatin1String("DO in ")), qPrintable(view->message()));
    }

    void rowLimit()
    {
        m_tab->setRowLimit(500);
        setText("SELECT g FROM generate_series(1, 1000000) g;");
        runAndWait();
        QVERIFY(model()->rowCount() >= 500);
        QVERIFY(model()->rowCount() < 1000000);
        QVERIFY(messages().contains(QLatin1String("stopped after")));
        QCOMPARE(m_tab->connection()->state(), pg::Connection::State::Ready);
    }

    void copyWithData()
    {
        setText("CREATE TEMP TABLE c (a int, b text);\nCOPY c FROM stdin;\n1\tone\n2\ttwo\n\\.\n"
                "SELECT * FROM c ORDER BY a;");
        m_tab->editor()->selectAll();
        runAndWait();
        QCOMPARE(model()->rowCount(), 2);
        QVERIFY(messages().contains(QLatin1String("COPY 2")));
    }

    void psqlCommandsAreSkipped()
    {
        setText("\\connect other\nSELECT 1;");
        m_tab->editor()->selectAll();
        runAndWait();
        QVERIFY(messages().contains(QLatin1String("Skipped psql command")));
        QCOMPARE(model()->rowCount(), 1);
    }

    // LISTEN in the editor, and what is sent to the channel shows in its
    // messages, also while the editor is idle.
    void notifications()
    {
        setText("LISTEN slonisko_editor;");
        runAndWait();
        bool sent = false;
        m_session->runner()->run("NOTIFY slonisko_editor, 'rows %1 changed'", this,
                                 [&](const pg::QueryOutcome &) { sent = true; });
        QTRY_VERIFY(sent);
        QTRY_VERIFY2(messages().contains(QLatin1String("Notification on \"slonisko_editor\"")),
                     qPrintable(messages()));
        QVERIFY(messages().contains(QLatin1String(": rows %1 changed")));
    }

    void psqlVariables()
    {
        setText("\\set n 3\n\\set who 'O''Brien'\n\\echo counting to :n\n"
                "SELECT g, :'who' AS who FROM generate_series(1, :n) g;");
        m_tab->editor()->selectAll();
        runAndWait();
        QCOMPARE(model()->rowCount(), 3);
        QCOMPARE(model()->index(0, 1).data().toString(), QStringLiteral("O'Brien"));
        QVERIFY(messages().contains(QLatin1String("counting to 3")));

        // They stay set for later runs in this editor, like in psql.
        setText("SELECT :n + 1;");
        runAndWait();
        QCOMPARE(model()->index(0, 0).data().toString(), QStringLiteral("4"));

        // Error positions point into the text as written, not as sent.
        setText("\\set long 'a much longer value'\nSELECT :'long', nope FROM (SELECT 1) s;");
        m_tab->editor()->selectAll();
        runAndWait();
        QVERIFY(m_tab->editor()->hasErrorAt(find("nope")));

        setText("SELECT :undefined_var;");
        runAndWait();
        QVERIFY(messages().contains(QLatin1String(":undefined_var is not set")));
    }

    void cancel()
    {
        setText("SELECT pg_sleep(30);");
        m_tab->run();
        QVERIFY(m_tab->isRunning());
        QTest::qWait(300);
        QElapsedTimer timer;
        timer.start();
        m_tab->cancel();
        QTRY_VERIFY_WITH_TIMEOUT(!m_tab->isRunning(), 5'000);
        QVERIFY(timer.elapsed() < 5'000);
        QVERIFY(messages().contains(QLatin1String("canceling statement")));
    }

    void explain()
    {
        setText("SELECT * FROM generate_series(1, 10) g WHERE g > 5;");
        m_tab->explain(false);
        QTRY_VERIFY(!m_tab->isRunning());
        const PlanModel *plan = m_tab->resultPanel()->plan()->model();
        QCOMPARE(plan->rowCount(), 1);
        QCOMPARE(plan->index(0, PlanModel::Operation).data().toString(),
                 QStringLiteral("Function Scan"));
        QVERIFY(!plan->plan().analyzed);
    }

    // A pinned plan keeps a tab of its own, after the pinned rows; the next
    // plan goes under Plan.
    void pinnedPlans()
    {
        ResultPanel *panel = m_tab->resultPanel();
        QVERIFY(!panel->pinPlanAction()->isEnabled()); // Nothing explained yet.
        setText("SELECT * FROM generate_series(1, 10) g;");
        m_tab->explain(false);
        QTRY_VERIFY(!m_tab->isRunning());
        QVERIFY(panel->pinPlanAction()->isEnabled());

        PlanView *first = panel->plan();
        panel->pinPlanAction()->trigger();
        QCOMPARE(panel->pinnedPlans(), QList<PlanView *> {first});
        QVERIFY(panel->plan() != first);
        QCOMPARE(panel->currentWidget(), static_cast<QWidget *>(first));
        QCOMPARE(panel->tabText(panel->indexOf(first)).left(14), QStringLiteral("Plan: SELECT *"));
        QVERIFY(panel->indexOf(panel->plan()) < panel->indexOf(first));
        QVERIFY(panel->indexOf(first) < panel->indexOf(panel->messages()));
        QVERIFY(!panel->pinPlanAction()->isEnabled()); // The new Plan is empty.
        QVERIFY(!panel->pinPlan());

        // An error under Plan leaves nothing to pin, and the pinned one as it was.
        setText("SELECT * FROM nope;");
        m_tab->explain(false);
        QTRY_VERIFY(!m_tab->isRunning());
        QVERIFY(!panel->pinPlanAction()->isEnabled());
        QCOMPARE(first->model()->index(0, PlanModel::Operation).data().toString(),
                 QStringLiteral("Function Scan"));

        // Pinned rows go before Plan, pinned plans after it.
        runSql("SELECT 1;");
        ResultView *rows = panel->pin();
        QVERIFY(rows);
        QVERIFY(panel->indexOf(rows) < panel->indexOf(panel->plan()));
        QVERIFY(panel->indexOf(panel->plan()) < panel->indexOf(first));

        setText("SELECT 2;");
        m_tab->explain(false);
        QTRY_VERIFY(!m_tab->isRunning());
        PlanView *second = panel->pinPlan();
        QCOMPARE(panel->pinnedPlans(), (QList<PlanView *> {first, second}));

        panel->closePinned(first);
        QCOMPARE(panel->pinnedPlans(), QList<PlanView *> {second});
        panel->closePinned(panel->plan());
        QVERIFY(panel->indexOf(panel->plan()) >= 0);
    }

    void explainAnalyzeRollsBack()
    {
        setText("CREATE TEMP TABLE ea (a int);");
        runAndWait();

        setText("INSERT INTO ea SELECT generate_series(1, 100);");
        m_tab->explain(true);
        QTRY_VERIFY(!m_tab->isRunning());
        QVERIFY(m_tab->resultPanel()->plan()->model()->plan().analyzed);
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_IDLE);

        setText("SELECT count(*) FROM ea;");
        runAndWait();
        QCOMPARE(model()->index(0, 0).data().toString(), QStringLiteral("0"));
    }

    void explainAnalyzeInsideTransaction()
    {
        setText("BEGIN; CREATE TEMP TABLE et (a int); INSERT INTO et VALUES (1);");
        m_tab->editor()->selectAll();
        runAndWait();
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_INTRANS);

        setText("INSERT INTO et VALUES (2);");
        m_tab->explain(true);
        QTRY_VERIFY(!m_tab->isRunning());
        // Still in the user's transaction, without the explained insert.
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_INTRANS);
        setText("SELECT count(*) FROM et;");
        runAndWait();
        QCOMPARE(model()->index(0, 0).data().toString(), QStringLiteral("1"));

        setText("ROLLBACK;");
        runAndWait();
    }

    void explainAsText()
    {
        setText("SELECT * FROM generate_series(1, 3)");
        m_tab->explain(false);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));
        PlanView *plan = m_tab->resultPanel()->plan();
        QCOMPARE(plan->viewMode(), PlanView::ViewMode::Tree);

        plan->modeTabs()->setCurrentIndex(1);
        QCOMPARE(plan->viewMode(), PlanView::ViewMode::Text);
        QVERIFY(plan->textView()->isVisibleTo(plan));
        const QString text = plan->textView()->text();
        QVERIFY2(text.contains(QLatin1String("Function Scan")), qPrintable(text));
        QVERIFY(text.contains(QLatin1String("(cost=")));

        // A failed explain leaves no stale plan text behind.
        setText("SELECT * FROM no_such_table_here");
        m_tab->explain(false);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));
        QVERIFY(plan->textView()->text().isEmpty());
    }

    void explainErrorIsMarked()
    {
        setText("SELECT nope FROM (SELECT 1) s;");
        m_tab->explain(false);
        QTRY_VERIFY(!m_tab->isRunning());
        // The position is in the user's text, not in the EXPLAIN prefix.
        QVERIFY(m_tab->editor()->hasErrorAt(find("nope")));
    }

    void editAndSave()
    {
        setText("CREATE TEMP TABLE ed (id int PRIMARY KEY, name text, note text);\n"
                "INSERT INTO ed VALUES (1, 'one', 'a'), (2, 'two', 'b'), (3, 'three', 'c');");
        m_tab->editor()->selectAll();
        runAndWait();

        setText("SELECT id, name, note, upper(name) AS shout FROM ed ORDER BY id;");
        runAndWait();
        QTRY_VERIFY(model()->isEditable());
        QCOMPARE(model()->editTarget().table, QStringLiteral("ed"));
        QVERIFY(!(model()->flags(model()->index(0, 3)) & Qt::ItemIsEditable)); // Computed.

        QVERIFY(model()->setData(model()->index(0, 1), QStringLiteral("uno")));
        model()->setNull({model()->index(0, 2)});
        model()->toggleDeleted({1});
        const int added = model()->addRow();
        QVERIFY(model()->setData(model()->index(added, 0), QStringLiteral("10")));
        QVERIFY(model()->setData(model()->index(added, 1), QStringLiteral("ten")));
        QVERIFY(model()->hasChanges());

        m_tab->saveChanges(false);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));
        QVERIFY2(messages().contains(QLatin1String("Saved 3 change(s).")), qPrintable(messages()));
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_IDLE);

        // The query ran again, showing the saved rows.
        QVERIFY(!model()->hasChanges());
        QCOMPARE(model()->rowCount(), 3);
        QCOMPARE(model()->index(0, 1).data().toString(), QStringLiteral("uno"));
        QCOMPARE(model()->index(0, 2).data().toString(), QStringLiteral("NULL"));
        QCOMPARE(model()->index(1, 0).data().toString(), QStringLiteral("3"));
        QCOMPARE(model()->index(2, 1).data().toString(), QStringLiteral("ten"));
    }

    void failedSaveKeepsEverything()
    {
        setText("CREATE TEMP TABLE fs (id int PRIMARY KEY, name text);\n"
                "INSERT INTO fs VALUES (1, 'one'), (2, 'two');");
        m_tab->editor()->selectAll();
        runAndWait();
        setText("SELECT * FROM fs ORDER BY id;");
        runAndWait();
        QTRY_VERIFY(model()->isEditable());

        QVERIFY(model()->setData(model()->index(0, 1), QStringLiteral("changed")));
        const int added = model()->addRow();
        QVERIFY(model()->setData(model()->index(added, 0), QStringLiteral("2"))); // Duplicate key.
        m_tab->saveChanges(false);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));
        QVERIFY(messages().contains(QLatin1String("duplicate key")));
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_IDLE); // Rolled back.
        QVERIFY(model()->hasChanges()); // Kept, to fix and save again.

        setText("SELECT name FROM fs WHERE id = 1;");
        runAndWait();
        QCOMPARE(model()->index(0, 0).data().toString(), QStringLiteral("one"));
    }

    void saveInsideTransaction()
    {
        setText("BEGIN; CREATE TEMP TABLE st (id int PRIMARY KEY, v int); INSERT INTO st VALUES "
                "(1, 1);");
        m_tab->editor()->selectAll();
        runAndWait();
        setText("SELECT * FROM st;");
        runAndWait();
        QTRY_VERIFY(model()->isEditable());
        QVERIFY(model()->setData(model()->index(0, 1), QStringLiteral("5")));
        m_tab->saveChanges(false);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));
        QVERIFY(messages().contains(QLatin1String("in the open transaction")));
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_INTRANS);
        QCOMPARE(model()->index(0, 1).data().toString(), QStringLiteral("5"));
        setText("ROLLBACK;");
        runAndWait();
    }

    void readOnlyResults()
    {
        setText("SELECT 1 AS one;");
        runAndWait();
        QVERIFY(!model()->isEditable());
        QVERIFY(model()->editTarget().reason.contains(QLatin1String("not come from a table")));
        QVERIFY(!(model()->flags(model()->index(0, 0)) & Qt::ItemIsEditable));
    }

    void files()
    {
        QTemporaryDir dir;
        const QString path = dir.filePath(QStringLiteral("script.sql"));
        QVERIFY(m_tab->isBlank());
        setText("SELECT 'žluťoučký';\n");
        QVERIFY(m_tab->isModified());
        QVERIFY(m_tab->title().startsWith(QLatin1String("Script*")));

        QString error;
        QVERIFY2(m_tab->saveFile(path, &error), qPrintable(error));
        QVERIFY(!m_tab->isModified());
        QVERIFY(m_tab->title().startsWith(QStringLiteral("script.sql ·")));
        QCOMPARE(m_tab->filePath(), path);
        QFile saved(path);
        QVERIFY(saved.open(QIODevice::ReadOnly));
        QCOMPARE(saved.readAll(), QStringLiteral("SELECT 'žluťoučký';\n").toUtf8());

        // Opened elsewhere, the same text; not modified.
        EditorPage other(m_browser.get(), QStringLiteral("Other"));
        QVERIFY(other.openFile(path, &error));
        QCOMPARE(other.editor()->utf8Text(), QStringLiteral("SELECT 'žluťoučký';\n").toUtf8());
        QVERIFY(!other.isModified());
        QVERIFY(!other.isBlank());

        // Windows line endings stay Windows line endings, new lines too.
        const QString crlf = dir.filePath(QStringLiteral("crlf.sql"));
        QFile file(crlf);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("SELECT 1;\r\nSELECT 2;\r\n");
        file.close();
        QVERIFY(other.openFile(crlf));
        other.editor()->setCursorPosition(other.editor()->utf8Text().size());
        other.editor()->SendScintilla(QsciScintillaBase::SCI_NEWLINE);
        QVERIFY(other.saveFile(crlf));
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(file.readAll(), QByteArray("SELECT 1;\r\nSELECT 2;\r\n\r\n"));

        QVERIFY(!other.saveFile(dir.filePath(QStringLiteral("missing/dir/x.sql")), &error));
        QVERIFY(!error.isEmpty());
    }

    void connectionColor()
    {
        auto profile = m_server->profile;
        profile.color = QStringLiteral("#c62828");
        auto red
            = std::make_unique<Session>(profile, Session::Credentials {m_server->password, {}});
        red->open();
        QTRY_COMPARE(red->state(), Session::State::Connected);
        m_tab->setSession(red.get());
        QCOMPARE(m_tab->color(), QColor(0xc6, 0x28, 0x28));

        auto *combo = m_tab->findChild<QComboBox *>();
        QVERIFY(combo);
        QCOMPARE(combo->property("connectionColor").value<QColor>(), QColor(0xc6, 0x28, 0x28));
        // Tinted towards red.
        const QColor button = combo->palette().color(QPalette::Button);
        QVERIFY(button.red() > button.blue());

        m_tab->setSession(nullptr);
        QVERIFY(!combo->property("connectionColor").value<QColor>().isValid());
    }

    void refreshShortcuts()
    {
        setText("SELECT clock_timestamp()::text;");
        runAndWait();
        const QString first = model()->index(0, 0).data().toString();
        QTableView *table = m_tab->resultPanel()->results()->table();
        m_tab->window()->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_tab->window()));
        m_tab->editor()->setText(QStringLiteral("-- something else entirely"));

        // F5 in the results runs their query again, whatever the editor holds now.
        table->setFocus();
        QTest::keyClick(table, Qt::Key_F5);
        QTRY_VERIFY(model()->rowCount() == 1 && model()->index(0, 0).data().toString() != first);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));

        const QString second = model()->index(0, 0).data().toString();
        QTest::keyClick(table, Qt::Key_R, Qt::ControlModifier);
        QTRY_VERIFY(model()->rowCount() == 1 && model()->index(0, 0).data().toString() != second);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));

        // A statement without rows leaves nothing to run again.
        setText("SELECT 1 WHERE false; CREATE TEMP TABLE nothing_to_show (a int);");
        m_tab->editor()->selectAll();
        runAndWait();
        const int before = model()->rowCount();
        m_tab->resultPanel()->results()->setFocus();
        QTest::keyClick(m_tab->resultPanel()->results(), Qt::Key_F5);
        QTest::qWait(200);
        QVERIFY(!m_tab->isRunning());
        QCOMPARE(model()->rowCount(), before);
    }

    // Pinned rows keep a tab of their own: the next statement's rows go
    // under Results, and the pinned ones run again and save in their tab.
    void pinnedResults()
    {
        ResultPanel *panel = m_tab->resultPanel();
        QVERIFY(!panel->pinAction()->isEnabled()); // Nothing run yet.
        setText("CREATE TEMP TABLE pin (id int PRIMARY KEY, v text);"
                "INSERT INTO pin VALUES (1, 'one'), (2, 'two');");
        m_tab->editor()->selectAll();
        runAndWait();
        QVERIFY(!panel->pinAction()->isEnabled()); // A message, not rows.

        runSql("SELECT id, v FROM pin ORDER BY id;");
        QTRY_VERIFY(model()->isEditable());
        QVERIFY(panel->pinAction()->isEnabled());
        ResultView *first = panel->results();
        panel->pinAction()->trigger();
        QCOMPARE(panel->pinnedResults(), QList<ResultView *> {first});
        QVERIFY(panel->results() != first);
        QCOMPARE(panel->currentWidget(), static_cast<QWidget *>(first));
        QVERIFY(panel->tabText(panel->indexOf(first)).startsWith(QLatin1String("SELECT id")));
        QVERIFY(panel->indexOf(first) < panel->indexOf(panel->plan()));
        QVERIFY(!panel->pinAction()->isEnabled()); // The new Results is empty.
        QVERIFY(!panel->pin());

        runSql("SELECT count(*) FROM pin;");
        QCOMPARE(panel->currentWidget(), static_cast<QWidget *>(panel->results()));
        QCOMPARE(model()->index(0, 0).data().toString(), QStringLiteral("2"));
        QCOMPARE(first->model()->rowCount(), 2);
        QVERIFY(first->model()->isEditable()); // Still.

        // Saving in the pinned view runs its query again, into it.
        QVERIFY(first->model()->setData(first->model()->index(0, 1), QStringLiteral("uno")));
        m_tab->saveChanges(first, false);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));
        QVERIFY(!first->model()->hasChanges());
        QCOMPARE(first->model()->index(0, 1).data().toString(), QStringLiteral("uno"));
        QTRY_VERIFY(first->model()->isEditable());
        QCOMPARE(model()->index(0, 0).data().toString(), QStringLiteral("2"));

        // So does Run Again.
        runSql("INSERT INTO pin VALUES (3, 'three');");
        panel->setCurrentWidget(first);
        m_tab->window()->show();
        QVERIFY(QTest::qWaitForWindowExposed(m_tab->window()));
        first->table()->setFocus();
        QTest::keyClick(first->table(), Qt::Key_F5);
        QTRY_COMPARE(first->model()->rowCount(), 3);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));
        QVERIFY(model()->rowCount() <= 1); // Results shows the INSERT, as before.

        // A second pin goes after the first.
        runSql("SELECT v FROM pin;");
        ResultView *second = panel->pin();
        QCOMPARE(panel->pinnedResults(), (QList<ResultView *> {first, second}));

        // Renamed in place: Enter keeps the name, Esc does not, and an empty
        // name is the statement again. The tooltip keeps the statement.
        const int tab = panel->indexOf(second);
        QLineEdit *edit = panel->renamePinned(second);
        QVERIFY(edit);
        QCOMPARE(edit->text(), QStringLiteral("SELECT v FROM pin"));
        QTest::keyClicks(edit, QStringLiteral("names"));
        QTest::keyClick(edit, Qt::Key_Return);
        QCOMPARE(panel->tabText(tab), QStringLiteral("names"));
        QCOMPARE(panel->tabToolTip(tab), QStringLiteral("SELECT v FROM pin"));
        edit = panel->renamePinned(second);
        QCOMPARE(edit->text(), QStringLiteral("names"));
        QTest::keyClicks(edit, QStringLiteral("other"));
        QTest::keyClick(edit, Qt::Key_Escape);
        QCOMPARE(panel->tabText(tab), QStringLiteral("names"));
        panel->setPinnedName(second, QString());
        QCOMPARE(panel->tabText(tab), QStringLiteral("SELECT v FROM pin"));
        QVERIFY(!panel->renamePinned(panel->results()));

        panel->closePinned(first);
        QCOMPARE(panel->pinnedResults(), QList<ResultView *> {second});
        // Results and the others stay, whatever is asked.
        panel->closePinned(panel->results());
        QCOMPARE(panel->indexOf(panel->results()), 0);
    }

    void editorAndResultsAreOnePage()
    {
        // The result panel lives inside the editor page, below the editor
        // and its search bar.
        QVERIFY(m_tab->isAncestorOf(m_tab->resultPanel()));
        auto *splitter = m_tab->findChild<QSplitter *>();
        QVERIFY(splitter);
        QVERIFY(splitter->widget(0)->isAncestorOf(m_tab->editor()));
        QVERIFY(splitter->widget(0)->isAncestorOf(m_tab->searchBar()));
        QCOMPARE(splitter->widget(1), static_cast<QWidget *>(m_tab->resultPanel()));
    }

    // Ctrl+C in the grid of an editor in the main window, as typed: every
    // selected cell, not just the current one.
    void copiesSelectedCellsInTheWindow()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        w.show();
        w.activateWindow();
        QVERIFY(QTest::qWaitForWindowActive(&w));
        EditorPage *editor = w.newEditor(m_session.get());
        QTRY_COMPARE(editor->connection()->state(), pg::Connection::State::Ready);
        // A table with a key: an editable grid, where typing starts editing.
        editor->editor()->setText(
            QStringLiteral("CREATE TEMP TABLE copied (g int PRIMARY KEY, t int);"
                           "INSERT INTO copied SELECT g, g * 10 FROM generate_series(1, 3) g;"
                           "SELECT * FROM copied ORDER BY g;"));
        editor->editor()->selectAll();
        editor->run();
        QVERIFY(QTest::qWaitFor([&] { return !editor->isRunning(); }, 10'000));
        QTRY_VERIFY(editor->resultPanel()->results()->model()->isEditable());

        ResultView *results = editor->resultPanel()->results();
        QTableView *table = results->table();
        QTRY_COMPARE(table->model()->rowCount(), 3);
        table->setFocus();
        QTRY_VERIFY(table->hasFocus());
        // Clicked, then shift-clicked: rows 1 and 2, both columns.
        QTest::mouseClick(table->viewport(), Qt::LeftButton, {},
                          table->visualRect(table->model()->index(0, 0)).center());
        QTest::mouseClick(table->viewport(), Qt::LeftButton, Qt::ShiftModifier,
                          table->visualRect(table->model()->index(1, 1)).center());
        QCOMPARE(table->selectionModel()->selectedIndexes().size(), 4);
        QGuiApplication::clipboard()->clear();
        QTest::keyClick(QApplication::focusWidget(), Qt::Key_C, Qt::ControlModifier);
        QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("1\t10\n2\t20"));
    }

    void resultPages()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        QCOMPARE(w.pages().size(), 1); // The first editor.

        const QByteArray sql = "SELECT g FROM generate_series(1, 5) g";
        ResultPage *page = w.showResult(m_session.get(), QStringLiteral("Five"), sql);
        QCOMPARE(w.currentPage(), page);
        QVERIFY(!w.currentEditor()); // Not an editor: Save does not apply.
        QCOMPARE(page->title(), QStringLiteral("Five"));
        QTRY_COMPARE(page->results()->model()->rowCount(), 5);
        QVERIFY(!page->results()->model()->isEditable());
        QVERIFY(page->results()->table()->isSortingEnabled()); // Read-only: sortable.

        // The same query again: the same page, shown and run again.
        w.newEditor(m_session.get());
        QCOMPARE(w.pages().size(), 3);
        QCOMPARE(w.showResult(m_session.get(), QStringLiteral("Five"), sql), page);
        QCOMPARE(w.currentPage(), page);
        QCOMPARE(w.pages().size(), 3);

        // Another query: a page of its own.
        ResultPage *other = w.showResult(m_session.get(), QStringLiteral("One"), "SELECT 1");
        QVERIFY(other != page);
        QCOMPARE(w.pages().size(), 4);

        // Closing pages; the last one closed brings a fresh editor.
        auto *tabs = qobject_cast<QTabWidget *>(page->parentWidget()->parentWidget());
        QVERIFY(tabs);
        while (tabs->count() > 1)
            QVERIFY(w.closePage(0));
        QVERIFY(w.closePage(0));
        QCOMPARE(w.pages().size(), 1);
        QVERIFY(w.currentEditor());
    }

    void objectOpensDetailsPage()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        runSql("CREATE TEMP TABLE details_demo (id int PRIMARY KEY, note text NOT NULL)");
        runSql("CREATE INDEX details_demo_note ON details_demo (note)");
        runSql("SELECT 'details_demo'::regclass::oid AS oid");
        const unsigned int oid = model()->index(0, 0).data().toString().toUInt();
        QVERIFY(oid > 0);

        ObjectPage *page = w.showObject(m_session.get(), {}, catalog::ObjectKind::Table, oid,
                                        QStringLiteral("details_demo"));
        QVERIFY(page);
        QTRY_VERIFY(!page->detail().title.isEmpty());
        QVERIFY(page->title().endsWith(QLatin1String("details_demo")));

        // A tab for the overview and one per list, counts in their labels.
        QStringList tabs;
        for (int tab = 0; tab < page->tabs()->count(); ++tab)
            tabs << page->tabs()->tabText(tab);
        QVERIFY2(tabs.first().contains(QLatin1String("Overview")), qPrintable(tabs.join(u',')));
        QVERIFY(tabs.contains(QStringLiteral("Columns (2)")));
        QVERIFY(tabs.contains(QStringLiteral("Indexes (2)")));
        QVERIFY(tabs.contains(QStringLiteral("Constraints (1)")));
        QVERIFY(tabs.contains(QStringLiteral("Triggers"))); // None: no count.

        // The same object again lands on the page it already has.
        QCOMPARE(w.showObject(m_session.get(), {}, catalog::ObjectKind::Table, oid,
                              QStringLiteral("details_demo")),
                 page);

        // The tree asks for it the same way.
        Q_EMIT w.browser()->objectRequested(m_session.get(), QString(),
                                            catalog::ObjectKind::Extension, extensionOid(),
                                            QStringLiteral("plpgsql"));
        auto *extension = qobject_cast<ObjectPage *>(w.currentPage());
        QVERIFY(extension);
        QTRY_COMPARE(extension->detail().title, QStringLiteral("plpgsql"));
        QVERIFY(extension->tabs()->count() >= 2); // Overview and Objects.
    }

    // Ctrl+click on a table's name in the script opens what it is.
    void ctrlClickOpensTheObject()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        runSql("DROP TABLE IF EXISTS click_target");
        runSql("CREATE TABLE click_target (id int PRIMARY KEY, note text)");
        runSql("SELECT 'click_target'::regclass::oid");
        const unsigned int oid = model()->index(0, 0).data().toString().toUInt();

        EditorPage *editor = w.currentEditor();
        QVERIFY(editor);
        editor->setSession(m_session.get());
        QTRY_COMPARE(editor->connection()->state(), pg::Connection::State::Ready);
        // The editor resolves names against the catalog data the session
        // loaded, which has to know the new table first.
        QTRY_VERIFY_WITH_TIMEOUT(
            m_session->snapshot()
                && m_session->snapshot()->findRelation(QString(), QStringLiteral("click_target")),
            15'000);
        editor->editor()->setText(QStringLiteral("SELECT * FROM click_target WHERE id > 1"));
        editor->editor()->refreshSemantics();
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));

        const qsizetype at = editor->editor()->utf8Text().indexOf("click_target") + 2;
        QTRY_VERIFY_WITH_TIMEOUT(editor->editor()->objectAt(at) != nullptr, 10'000);
        QCOMPARE(editor->editor()->objectAt(at)->oid, oid);

        // Ctrl over the name shows it is a link; without Ctrl it is text,
        // and so is a name the catalog knows nothing about.
        // Several moves, as a real mouse sends: Scintilla puts the text
        // cursor back on each of them and the hand has to survive that.
        for (int i = 0; i < 3; ++i)
            moveTo(editor->editor(), at, Qt::ControlModifier);
        QCOMPARE(editor->editor()->viewport()->cursor().shape(), Qt::PointingHandCursor);
        moveTo(editor->editor(), at, Qt::NoModifier);
        QCOMPARE(editor->editor()->viewport()->cursor().shape(), Qt::IBeamCursor);
        moveTo(editor->editor(), editor->editor()->utf8Text().indexOf("WHERE") + 1,
               Qt::ControlModifier);
        QCOMPARE(editor->editor()->viewport()->cursor().shape(), Qt::IBeamCursor);

        // A plain click leaves the editor alone, and so does a Ctrl+drag.
        // Only press and release in one place opens a page.
        const int pages = int(w.pages().size());
        clickAt(editor->editor(), at, Qt::NoModifier);
        QCOMPARE(w.pages().size(), std::size_t(pages));

        clickAt(editor->editor(), at, Qt::ControlModifier, at + 20);
        QTest::qWait(100);
        QCOMPARE(w.pages().size(), std::size_t(pages));

        clickAt(editor->editor(), at, Qt::ControlModifier);
        QTRY_COMPARE(w.pages().size(), std::size_t(pages + 1));
        auto *page = qobject_cast<ObjectPage *>(w.currentPage());
        QVERIFY(page);
        QCOMPARE(page->oid(), oid);
        QCOMPARE(page->kind(), catalog::ObjectKind::Table);
        QTRY_COMPARE(page->detail().title, QStringLiteral("public.click_target"));

        runSql("DROP TABLE IF EXISTS click_target");
    }

    void objectPageShowsADiagram()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        runSql("CREATE TEMP TABLE erd_parent (id int PRIMARY KEY)");
        runSql("CREATE TEMP TABLE erd_child (id int PRIMARY KEY, "
               "parent_id int REFERENCES erd_parent (id))");
        runSql("SELECT 'erd_child'::regclass::oid");
        const unsigned int child = model()->index(0, 0).data().toString().toUInt();

        ObjectPage *page = w.showObject(m_session.get(), {}, catalog::ObjectKind::Table, child,
                                        QStringLiteral("erd_child"));
        QVERIFY(page->diagram());
        QTRY_VERIFY(!page->detail().title.isEmpty());

        // The tab is there, but its queries wait until it is opened.
        const int diagramTab = tabNamed(page, QStringLiteral("Diagram"));
        QVERIFY(diagramTab >= 0);
        QVERIFY(page->diagram()->graph().isEmpty());
        QTest::qWait(200);
        QVERIFY(page->diagram()->graph().isEmpty());

        page->tabs()->setCurrentIndex(diagramTab);
        QTRY_COMPARE(page->diagram()->graph().nodes.size(), 2u);
        QCOMPARE(page->diagram()->graph().focus, child);
        QCOMPARE(page->diagram()->graph().edges.size(), 1u);

        // One item per table plus one per foreign key, and the whole
        // diagram is inside the scene.
        QGraphicsScene *scene = page->diagram()->scene();
        QCOMPARE(scene->items().size(), 3);
        QVERIFY(scene->sceneRect().contains(scene->itemsBoundingRect()));
    }

    void objectPagePreviewsData()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        runSql("DROP TABLE IF EXISTS \"Preview Rows\" CASCADE");
        runSql("CREATE TABLE \"Preview Rows\" AS SELECT n FROM generate_series(1, 1500) n");
        runSql("SELECT '\"Preview Rows\"'::regclass::oid");
        const unsigned int table = model()->index(0, 0).data().toString().toUInt();

        ObjectPage *page = w.showObject(m_session.get(), {}, catalog::ObjectKind::Table, table,
                                        QStringLiteral("Preview Rows"));
        QVERIFY(page->data());
        QTRY_VERIFY(!page->detail().title.isEmpty());

        // Nothing runs until the tab is opened.
        const int dataTab = tabNamed(page, QStringLiteral("Data"));
        QVERIFY(dataTab >= 0);
        QVERIFY(!page->data()->showsRows());

        page->tabs()->setCurrentIndex(dataTab);
        QTRY_VERIFY(page->data()->showsRows() && !page->data()->isRunning());
        QCOMPARE(page->data()->model()->rowCount(), catalog::PreviewRows);
        QVERIFY(page->data()->note().contains(QString::number(catalog::PreviewRows)));

        // A refresh of the page keeps the tab open and reads the rows again.
        runSql("DELETE FROM \"Preview Rows\" WHERE n > 10");
        page->refresh();
        QTRY_COMPARE(page->data()->model()->rowCount(), 10);
        QCOMPARE(page->tabs()->currentWidget(), page->data());
        QVERIFY(page->data()->note().isEmpty());

        // A sequence has no rows to show.
        runSql("CREATE TEMP SEQUENCE preview_seq");
        runSql("SELECT 'preview_seq'::regclass::oid");
        const unsigned int seq = model()->index(0, 0).data().toString().toUInt();
        ObjectPage *seqPage = w.showObject(m_session.get(), {}, catalog::ObjectKind::Sequence, seq,
                                           QStringLiteral("preview_seq"));
        QVERIFY(!seqPage->data());

        runSql("DROP TABLE \"Preview Rows\"");
    }

    // Dependencies, asked for in the tree, open the object's page at them.
    void objectPageShowsDependencies()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        runSql("DROP TABLE IF EXISTS deps_base CASCADE");
        runSql("CREATE TABLE deps_base (id int PRIMARY KEY, note text)");
        runSql("CREATE VIEW deps_view AS SELECT note FROM deps_base");
        runSql("CREATE FUNCTION deps_fn() RETURNS bigint LANGUAGE plpgsql "
               "AS $$BEGIN RETURN (SELECT count(*) FROM deps_base); END$$");
        runSql("SELECT 'deps_base'::regclass::oid, 'deps_view'::regclass::oid");
        const unsigned int base = model()->index(0, 0).data().toString().toUInt();
        const unsigned int view = model()->index(0, 1).data().toString().toUInt();

        Q_EMIT w.browser()->dependenciesRequested(m_session.get(), QString(),
                                                  catalog::ObjectKind::Table, base,
                                                  QStringLiteral("deps_base"));
        auto *page = qobject_cast<ObjectPage *>(w.currentPage());
        QVERIFY(page);
        QVERIFY(page->dependencies());
        QTRY_COMPARE(page->tabs()->currentWidget(), page->dependencies());
        QTreeWidget *tree = page->dependencies()->tree();
        QTRY_VERIFY_WITH_TIMEOUT(tree->topLevelItemCount() > 0, 15'000);

        auto row = [&](const QString &identity) -> QTreeWidgetItem * {
            const QList<QTreeWidgetItem *> found
                = tree->findItems(identity, Qt::MatchExactly | Qt::MatchRecursive);
            return found.isEmpty() ? nullptr : found.first();
        };
        QTreeWidgetItem *viewRow = row(QStringLiteral("public.deps_view"));
        QVERIFY(viewRow);
        QCOMPARE(viewRow->text(3), QStringLiteral("note"));
        QVERIFY(row(QStringLiteral("public.deps_fn()")));
        QVERIFY2(page->dependencies()->summary().contains(QLatin1String("CASCADE")),
                 qPrintable(page->dependencies()->summary()));

        // The id column: the view does not use it, the function's count(*) neither.
        QComboBox *column = page->dependencies()->columnBox();
        QVERIFY(column->isVisibleTo(page));
        column->setCurrentIndex(column->findData(QStringLiteral("id")));
        QVERIFY(!row(QStringLiteral("public.deps_view")));
        QVERIFY(!row(QStringLiteral("public.deps_fn()")));
        QVERIFY(row(QStringLiteral("deps_base_pkey on public.deps_base")));
        column->setCurrentIndex(0);

        // A dependent opens its own page.
        const std::size_t pages = w.pages().size();
        Q_EMIT tree->itemActivated(row(QStringLiteral("public.deps_view")), 0);
        QTRY_COMPARE(w.pages().size(), pages + 1);
        auto *opened = qobject_cast<ObjectPage *>(w.currentPage());
        QVERIFY(opened);
        QCOMPARE(opened->oid(), view);
        QCOMPARE(opened->kind(), catalog::ObjectKind::View);

        runSql("DROP TABLE deps_base CASCADE");
        runSql("DROP FUNCTION deps_fn()");
    }

    // The diagram opens on the table it is about, big enough to read,
    // rather than fitted to nothing while its tab was still hidden.
    void diagramOpensOnItsTable()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        runSql("CREATE TEMP TABLE erd_hub (id int PRIMARY KEY)");
        for (int i = 0; i < 6; ++i) {
            runSql(QStringLiteral("CREATE TEMP TABLE erd_spoke%1 "
                                  "(id int PRIMARY KEY, hub_id int REFERENCES erd_hub (id))")
                       .arg(i)
                       .toUtf8()
                       .constData());
        }
        runSql("SELECT 'erd_hub'::regclass::oid");
        const unsigned int hub = model()->index(0, 0).data().toString().toUInt();

        ObjectPage *page = w.showObject(m_session.get(), {}, catalog::ObjectKind::Table, hub,
                                        QStringLiteral("erd_hub"));
        w.resize(900, 600);
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        QTRY_VERIFY(!page->detail().title.isEmpty());
        page->tabs()->setCurrentIndex(tabNamed(page, QStringLiteral("Diagram")));
        QTRY_COMPARE(page->diagram()->graph().nodes.size(), 7u);
        QTest::qWait(100);

        // The export menu copies the text formats instead of asking for a file.
        auto *exportMenu = page->findChild<QMenu *>(QStringLiteral("diagramExportMenu"));
        QVERIFY(exportMenu);
        QCOMPARE(exportMenu->actions().size(), 8); // Two copies, a separator, five saves.
        QGuiApplication::clipboard()->clear();
        exportMenu->findChild<QAction *>(QStringLiteral("copyMermaid"))->trigger();
        QCOMPARE(QGuiApplication::clipboard()->text(),
                 catalog::erdToMermaid(page->diagram()->graph()));
        exportMenu->findChild<QAction *>(QStringLiteral("copyGraphviz"))->trigger();
        QCOMPARE(QGuiApplication::clipboard()->text(), catalog::erdToDot(page->diagram()->graph()));

        ErdView *view = page->diagram();
        const qreal scale = view->transform().m11();
        QVERIFY2(scale >= 0.69, qPrintable(QString::number(scale))); // Still readable.
        QVERIFY(scale <= 1.0); // Never blown up.

        // The table the diagram is about is in view, and the whole of it.
        const QRectF focus = view->focusBox();
        QVERIFY(!focus.isNull());
        const QRectF visible = view->mapToScene(view->viewport()->rect()).boundingRect();
        QVERIFY2(visible.contains(focus),
                 qPrintable(QStringLiteral("%1,%2 %3x%4 in %5,%6 %7x%8")
                                .arg(focus.x())
                                .arg(focus.y())
                                .arg(focus.width())
                                .arg(focus.height())
                                .arg(visible.x())
                                .arg(visible.y())
                                .arg(visible.width())
                                .arg(visible.height())));
    }

    // A schema shows every table it holds, in layers.
    void schemaPageShowsADiagram()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        runSql("DROP SCHEMA IF EXISTS erd_schema CASCADE");
        runSql("CREATE SCHEMA erd_schema");
        runSql("CREATE TABLE erd_schema.author (id int PRIMARY KEY, name text)");
        runSql("CREATE TABLE erd_schema.book (id int PRIMARY KEY, "
               "author_id int REFERENCES erd_schema.author (id))");
        runSql(
            "CREATE TABLE erd_schema.page (book_id int REFERENCES erd_schema.book (id), no int)");
        runSql("SELECT oid FROM pg_namespace WHERE nspname = 'erd_schema'");
        const unsigned int schema = model()->index(0, 0).data().toString().toUInt();

        ObjectPage *page = w.showObject(m_session.get(), {}, catalog::ObjectKind::Schema, schema,
                                        QStringLiteral("erd_schema"));
        QTRY_VERIFY(!page->detail().title.isEmpty());
        QVERIFY(page->diagram());
        page->tabs()->setCurrentIndex(tabNamed(page, QStringLiteral("Diagram")));
        QTRY_COMPARE(page->diagram()->graph().nodes.size(), 3u);

        // No table is the focus, and the layers follow the keys: author
        // above book above page.
        const catalog::ErdGraph &graph = page->diagram()->graph();
        QCOMPARE(graph.focus, 0u);
        QVERIFY(page->diagram()->focusBox().isNull());
        const catalog::ErdLayout layout = catalog::layoutFor(graph);
        auto boxOf = [&](const char *name) {
            const auto it
                = std::ranges::find(graph.nodes, QString::fromUtf8(name), &catalog::ErdNode::name);
            return layout.placement(it->oid)->box;
        };
        QVERIFY(boxOf("author").bottom() < boxOf("book").top());
        QVERIFY(boxOf("book").bottom() < boxOf("page").top());

        runSql("DROP SCHEMA IF EXISTS erd_schema CASCADE");
    }

    // A database shows every schema, each in a frame of its own.
    void databasePageShowsADiagram()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        runSql("DROP SCHEMA IF EXISTS erd_db_a CASCADE");
        runSql("DROP SCHEMA IF EXISTS erd_db_b CASCADE");
        runSql("CREATE SCHEMA erd_db_a");
        runSql("CREATE SCHEMA erd_db_b");
        runSql("CREATE TABLE erd_db_a.parent (id int PRIMARY KEY)");
        runSql("CREATE TABLE erd_db_a.child (id int PRIMARY KEY, "
               "parent_id int REFERENCES erd_db_a.parent (id))");
        runSql("CREATE TABLE erd_db_b.other (id int PRIMARY KEY)");
        runSql("SELECT oid FROM pg_database WHERE datname = current_database()");
        const unsigned int database = model()->index(0, 0).data().toString().toUInt();

        ObjectPage *page = w.showObject(m_session.get(), {}, catalog::ObjectKind::Database,
                                        database, QStringLiteral("postgres"));
        QTRY_VERIFY(!page->detail().title.isEmpty());
        QVERIFY(page->diagram());
        page->tabs()->setCurrentIndex(tabNamed(page, QStringLiteral("Diagram")));
        QTRY_VERIFY(page->diagram()->graph().nodes.size() >= 3u);

        const catalog::ErdGraph &graph = page->diagram()->graph();
        QStringList schemas;
        for (const catalog::ErdNode &node : graph.nodes) {
            if (!schemas.contains(node.schema))
                schemas << node.schema;
        }
        QVERIFY(schemas.contains(QStringLiteral("erd_db_a")));
        QVERIFY(schemas.contains(QStringLiteral("erd_db_b")));

        // Every schema gets a frame, drawn behind its tables.
        const catalog::ErdLayout layout = catalog::layoutFor(graph);
        QCOMPARE(layout.clusters.size(), std::size_t(schemas.size()));
        QVERIFY(page->diagram()->scene()->items().size()
                > int(graph.nodes.size() + graph.edges.size()));

        runSql("DROP SCHEMA IF EXISTS erd_db_a CASCADE");
        runSql("DROP SCHEMA IF EXISTS erd_db_b CASCADE");
    }

    // A view has no foreign keys, so it gets no diagram tab at all.
    void viewHasNoDiagram()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        runSql("CREATE TEMP VIEW erd_view AS SELECT 1 AS n");
        runSql("SELECT 'erd_view'::regclass::oid");
        const unsigned int oid = model()->index(0, 0).data().toString().toUInt();

        ObjectPage *page = w.showObject(m_session.get(), {}, catalog::ObjectKind::View, oid,
                                        QStringLiteral("erd_view"));
        QTRY_VERIFY(!page->detail().title.isEmpty());
        QVERIFY(!page->diagram());
        for (int tab = 0; tab < page->tabs()->count(); ++tab)
            QVERIFY(page->tabs()->tabText(tab) != QLatin1String("Diagram"));
    }

    void monitoringOpensResultPage()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        Q_EMIT w.browser()->monitoringRequested(m_session.get(), QStringLiteral("sessions"));
        auto *page = qobject_cast<ResultPage *>(w.currentPage());
        QVERIFY(page);
        QCOMPARE(page->title(), QStringLiteral("Sessions"));
        QTRY_VERIFY(page->results()->model()->rowCount() > 0);
        QVERIFY(page->cancelAction()->isVisible());

        // System Info lists no processes to signal.
        Q_EMIT w.browser()->monitoringRequested(m_session.get(), QStringLiteral("overview"));
        page = qobject_cast<ResultPage *>(w.currentPage());
        QCOMPARE(page->title(), QStringLiteral("Server Overview"));
        QVERIFY(!page->cancelAction()->isVisible());
    }

    // Sessions: the selected one's query cancelled, then the session
    // terminated, each after asking; refreshing keeps it selected.
    void processActions()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        const int pid = m_tab->connection()->backendPid();
        setText("SELECT pg_sleep(30);");
        m_tab->run();
        QTRY_VERIFY(m_tab->isRunning());

        ResultPage *page = w.showMonitoring(m_session.get(), QStringLiteral("sessions"));
        QVERIFY(page);
        ResultView *view = page->results();
        QTRY_VERIFY(!view->isRunning() && view->model()->rowCount() > 0);
        QVERIFY(!page->cancelAction()->isEnabled()); // Nothing selected.
        const int column = view->columnIndex(QStringLiteral("pid"));
        int row = -1;
        for (int r = 0; r < view->model()->rowCount(); ++r) {
            if (view->model()->index(r, column).data().toInt() == pid)
                row = r;
        }
        QVERIFY(row >= 0);
        view->table()->selectionModel()->select(view->model()->index(row, 3),
                                                QItemSelectionModel::ClearAndSelect);
        QCOMPARE(page->selectedPids(), std::vector<int> {pid});
        QVERIFY(page->cancelAction()->isEnabled());

        QString asked;
        bool answer = false;
        page->setConfirm([&](const QString &question) {
            asked = question;
            return answer;
        });
        page->cancelAction()->trigger();
        QVERIFY(asked.contains(QString::number(pid)));
        QTest::qWait(300);
        QVERIFY(m_tab->isRunning()); // Not confirmed.

        answer = true;
        page->cancelAction()->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(!m_tab->isRunning(), 5'000);
        QVERIFY(messages().contains(QLatin1String("canceling statement due to user request")));
        QTRY_COMPARE(view->note(), QStringLiteral("Cancelled 1 query(s)."));
        // Refreshed, with the same session still selected.
        QTRY_VERIFY(!view->isRunning());
        QCOMPARE(page->selectedPids(), std::vector<int> {pid});

        page->terminateAction()->trigger();
        QVERIFY(asked.startsWith(QLatin1String("Terminate 1 session(s)")));
        QTRY_COMPARE(view->note(), QStringLiteral("Terminated 1 session(s)."));
        // Gone from the list once the server has let it go.
        QVERIFY(QTest::qWaitFor(
            [&] {
                if (!view->isRunning() && !page->selectedPids().empty())
                    page->refresh();
                return !view->isRunning() && page->selectedPids().empty();
            },
            5'000));
    }

    // Auto-refresh runs the query again while the page is shown.
    void autoRefresh()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        w.show();
        QVERIFY(QTest::qWaitForWindowExposed(&w));
        ResultPage *page
            = w.showResult(m_session.get(), QStringLiteral("Now"), "SELECT clock_timestamp()");
        ResultView *view = page->results();
        QTRY_VERIFY(!view->isRunning() && view->model()->rowCount() == 1);
        QCOMPARE(page->autoRefresh(), 0);
        QSignalSpy finished(view, &ResultView::finished);
        QVERIFY(!finished.wait(2'500)); // Off.

        page->setAutoRefresh(2);
        QCOMPARE(page->autoRefreshBox()->currentText(), QStringLiteral("Every 2 s"));
        const QString before = view->model()->index(0, 0).data().toString();
        view->table()->setColumnWidth(0, 333);
        QVERIFY(finished.wait(4'000));
        QVERIFY(view->model()->index(0, 0).data().toString() != before);
        QCOMPARE(view->table()->columnWidth(0), 333); // As the user left it.
    }

    // Regression: closing the window with several editors crashed.
    void mainWindowClosesWithEditors()
    {
        QStandardPaths::setTestModeEnabled(true); // Keep away from the real settings.
        auto window = std::make_unique<MainWindow>();
        window->newEditor(m_session.get());
        window->newEditor(m_session.get());
        window->show();
        QTest::qWait(100);
        window.reset();
    }

    void sessionGoingAwayDisconnects()
    {
        auto session = std::make_unique<Session>(m_server->profile,
                                                 Session::Credentials {m_server->password, {}});
        session->open();
        QTRY_COMPARE(session->state(), Session::State::Connected);
        m_tab->setSession(session.get());
        QTRY_COMPARE(m_tab->connection()->state(), pg::Connection::State::Ready);
        session->close();
        Q_EMIT m_browser->sessionsChanged();
        QCOMPARE(m_tab->connection()->state(), pg::Connection::State::Disconnected);
        QVERIFY(!m_tab->session());
    }

    // A statement the network left hanging ends at once, without waiting
    // for the server; the editor stays on the session and connects again.
    void reconnectEndsAHangingStatement()
    {
        auto session = std::make_unique<Session>(m_server->profile,
                                                 Session::Credentials {m_server->password, {}});
        session->open();
        QTRY_COMPARE(session->state(), Session::State::Connected);
        m_tab->setSession(session.get());
        QTRY_COMPARE(m_tab->connection()->state(), pg::Connection::State::Ready);

        setText("SELECT pg_sleep(30);");
        m_tab->run();
        QVERIFY(m_tab->isRunning());
        session->reconnect();
        QVERIFY(!m_tab->isRunning());
        QVERIFY2(messages().contains(QLatin1String("closed to reconnect")), qPrintable(messages()));
        QCOMPARE(m_tab->session(), session.get());

        QTRY_COMPARE(session->state(), Session::State::Connected);
        QTRY_COMPARE(m_tab->connection()->state(), pg::Connection::State::Ready);
        QCOMPARE(m_tab->session(), session.get());
        setText("SELECT 42;");
        runAndWait();
        QCOMPARE(model()->index(0, 0).data().toString(), QStringLiteral("42"));
    }

    // Through the tree, which asks first when editors would lose work.
    void reconnectAsksWhenEditorsHaveWork()
    {
        QSettings settings(m_dir.filePath(QStringLiteral("reconnect.ini")), QSettings::IniFormat);
        config::ConnectionProfile profile = m_server->profile;
        profile.id = QUuid::createUuid();
        profile.passwordMode = config::PasswordMode::Save;
        config::ProfileStore(settings).save(profile);
        config::PasswordStore(settings, false)
            .write(profile.id, config::PasswordStore::Secret::Postgres, m_server->password, this);
        ConnectionBrowser browser(settings, false);
        browser.connectProfile(profile.id);
        QTRY_COMPARE(browser.connectedSessions().size(), std::size_t(1));
        Session *session = browser.connectedSessions().front();

        EditorPage editor(&browser, QStringLiteral("Busy"));
        editor.setSession(session);
        QTRY_COMPARE(editor.connection()->state(), pg::Connection::State::Ready);
        editor.begin();
        QTRY_COMPARE(editor.connection()->transactionStatus(), PQTRANS_INTRANS);

        QString asked;
        browser.setConfirm([&asked](const QString &question) {
            asked = question;
            return false;
        });
        QVERIFY(!browser.reconnectProfile(profile.id));
        QVERIFY2(asked.contains(QLatin1String("Reconnecting")), qPrintable(asked));
        QCOMPARE(session->state(), Session::State::Connected);
        QCOMPARE(editor.connection()->transactionStatus(), PQTRANS_INTRANS);

        browser.setConfirm([](const QString &) { return true; });
        QVERIFY(browser.reconnectProfile(profile.id));
        QCOMPARE(session->state(), Session::State::Connecting);
        QTRY_COMPARE(session->state(), Session::State::Connected);
        QCOMPARE(browser.connectedSessions().front(), session); // The same one.
        QCOMPARE(editor.session(), session);
        QTRY_COMPARE(editor.connection()->state(), pg::Connection::State::Ready);
        QCOMPARE(editor.connection()->transactionStatus(), PQTRANS_IDLE); // Rolled back.
    }

    // Schema documentation is offered on a database, not on its connection.
    void documentationFromDatabaseMenu()
    {
        QSettings settings(m_dir.filePath(QStringLiteral("docgen.ini")), QSettings::IniFormat);
        config::ConnectionProfile profile = m_server->profile;
        profile.id = QUuid::createUuid();
        profile.passwordMode = config::PasswordMode::Save;
        config::ProfileStore(settings).save(profile);
        config::PasswordStore(settings, false)
            .write(profile.id, config::PasswordStore::Secret::Postgres, m_server->password, this);
        ConnectionBrowser browser(settings, false);
        browser.connectProfile(profile.id);
        QTRY_COMPARE(browser.connectedSessions().size(), std::size_t(1));

        BrowserModel *model = browser.model();
        const QModelIndex connection = model->profileIndex(profile.id);
        if (model->canFetchMore(connection))
            model->fetchMore(connection);
        QTRY_VERIFY(model->rowCount(connection) > 0);
        const QModelIndex database = model->index(0, 0, connection);
        QCOMPARE(database.data(BrowserModel::NodeTypeRole).value<BrowserModel::NodeType>(),
                 BrowserModel::NodeType::Database);

        const auto menuOf = [&browser](const QModelIndex &index) {
            browser.view()->setCurrentIndex(index);
            auto menu = std::make_unique<QMenu>();
            browser.fillContextMenu(*menu, index);
            return menu;
        };
        const auto find = [](const QMenu &menu, const char *text) -> QAction * {
            for (QAction *action : menu.actions()) {
                if (action->text().startsWith(QLatin1String(text)))
                    return action;
            }
            return nullptr;
        };
        QVERIFY(!find(*menuOf(connection), "Generate Schema"));
        QVERIFY(!find(*menuOf(connection), "Database &Quality"));
        const auto menu = menuOf(database);
        QAction *action = find(*menu, "Generate Schema");
        QVERIFY(action);

        QSignalSpy requested(&browser, &ConnectionBrowser::documentationRequested);
        action->trigger();
        QCOMPARE(requested.size(), 1);
        QCOMPARE(requested.front().at(0).value<Session *>(), browser.connectedSessions().front());
        QCOMPARE(requested.front().at(1).toString(), profile.database);

        // The quality report beside it.
        QAction *report = find(*menu, "Database &Quality");
        QVERIFY(report);
        QSignalSpy reportRequested(&browser, &ConnectionBrowser::qualityReportRequested);
        report->trigger();
        QCOMPARE(reportRequested.size(), 1);
        QCOMPARE(reportRequested.front().at(1).toString(), profile.database);
    }

    // A details page waiting behind a query that never comes back loads
    // again once the session has reconnected.
    void detailsPageComesBackAfterReconnect()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        auto session = std::make_unique<Session>(m_server->profile,
                                                 Session::Credentials {m_server->password, {}});
        session->open();
        QTRY_COMPARE(session->state(), Session::State::Connected);
        ObjectPage *page = w.showObject(session.get(), {}, catalog::ObjectKind::Extension,
                                        extensionOid(), QStringLiteral("plpgsql"));
        QTRY_COMPARE(page->detail().title, QStringLiteral("plpgsql"));
        QVERIFY(!page->tabs()->isHidden());

        // Its Reconnect asks the tree, which owns the session.
        QAction *reconnect = nullptr;
        for (QAction *action : page->findChildren<QAction *>()) {
            if (action->text() == QLatin1String("Reconnect"))
                reconnect = action;
        }
        QVERIFY(reconnect && reconnect->isEnabled());
        QSignalSpy asked(page, &ObjectPage::reconnectRequested);
        reconnect->trigger();
        QCOMPARE(asked.size(), 1);
        QCOMPARE(asked.front().front().value<Session *>(), session.get());

        session->runner()->run("SELECT pg_sleep(30)", this, [](const pg::QueryOutcome &) { });
        page->refresh(); // Waits behind it.
        session->reconnect();
        QVERIFY(page->tabs()->isHidden()); // "Reconnecting…"
        QTRY_VERIFY(!page->tabs()->isHidden());
        QCOMPARE(page->detail().title, QStringLiteral("plpgsql"));
    }

    // A DBA view hanging on its own connection runs again after a reconnect.
    void resultPageComesBackAfterReconnect()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        auto session = std::make_unique<Session>(m_server->profile,
                                                 Session::Credentials {m_server->password, {}});
        session->open();
        QTRY_COMPARE(session->state(), Session::State::Connected);
        ResultPage *page = w.showResult(session.get(), QStringLiteral("Slow, then not"),
                                        "SELECT g FROM generate_series(1, 3) g, pg_sleep(0.5)");
        QVERIFY(page->results()->isRunning());

        session->reconnect();
        QCOMPARE(page->connection()->state(), pg::Connection::State::Disconnected);
        QTRY_COMPARE(session->state(), Session::State::Connected);
        QTRY_COMPARE(page->results()->model()->rowCount(), 3);
        QCOMPARE(page->connection()->state(), pg::Connection::State::Ready);
    }

    void commitsBeforeClosing()
    {
        QString asked;
        bool couldCommit = false;
        m_tab->setTransactionPrompt([&](const QString &question, bool canCommit) {
            asked = question;
            couldCommit = canCommit;
            return EditorPage::TransactionChoice::Commit;
        });
        QVERIFY(m_tab->maybeClose()); // Nothing open: no question.
        QVERIFY(asked.isEmpty());

        runSql("BEGIN");
        runSql("CREATE TABLE tx_committed (i int)");
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_INTRANS);
        QVERIFY(m_tab->maybeClose());
        QVERIFY(couldCommit);
        QVERIFY(asked.contains(QLatin1String("transaction open")));
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_IDLE);
        QCOMPARE(tableCount("tx_committed"), 1);
        runSql("DROP TABLE tx_committed");
    }

    void cancelKeepsTransaction()
    {
        m_tab->setTransactionPrompt(
            [](const QString &, bool) { return EditorPage::TransactionChoice::Cancel; });
        runSql("BEGIN");
        QVERIFY(!m_tab->maybeClose());
        QVERIFY(!m_tab->changeConnection(nullptr));
        QCOMPARE(m_tab->session(), m_session.get());
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_INTRANS);
        runSql("ROLLBACK");
    }

    void switchingRollsBack()
    {
        m_tab->setTransactionPrompt(
            [](const QString &, bool) { return EditorPage::TransactionChoice::RollBack; });
        runSql("BEGIN");
        runSql("CREATE TABLE tx_rolled_back (i int)");
        QVERIFY(m_tab->changeConnection(nullptr));
        QVERIFY(!m_tab->session());
        m_tab->setSession(m_session.get());
        QTRY_COMPARE(m_tab->connection()->state(), pg::Connection::State::Ready);
        QCOMPARE(tableCount("tx_rolled_back"), 0);
    }

    void failedTransactionCannotCommit()
    {
        std::optional<bool> couldCommit;
        m_tab->setTransactionPrompt([&](const QString &, bool canCommit) {
            couldCommit = canCommit;
            return EditorPage::TransactionChoice::Commit; // Not offered; refused.
        });
        runSql("BEGIN");
        runSql("SELECT 1/0");
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_INERROR);
        QVERIFY(!m_tab->maybeClose());
        QCOMPARE(couldCommit, std::optional<bool>(false));
        runSql("ROLLBACK");
    }

    void failedCommitKeepsPage()
    {
        m_tab->setTransactionPrompt(
            [](const QString &, bool) { return EditorPage::TransactionChoice::Commit; });
        runSql("BEGIN");
        runSql("CREATE TEMP TABLE tx_deferred (i int UNIQUE DEFERRABLE INITIALLY DEFERRED)");
        runSql("INSERT INTO tx_deferred VALUES (1), (1)");
        QVERIFY(!m_tab->maybeClose()); // COMMIT fails on the deferred check.
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_IDLE);
        QVERIFY(messages().contains(QLatin1String("duplicate key")));
    }

    void runningStatementIsStopped()
    {
        std::optional<bool> couldCommit;
        m_tab->setTransactionPrompt([&](const QString &, bool canCommit) {
            couldCommit = canCommit;
            return EditorPage::TransactionChoice::RollBack;
        });
        setText("SELECT pg_sleep(30)");
        m_tab->editor()->setModified(false);
        m_tab->run();
        QVERIFY(m_tab->isRunning());
        QVERIFY(m_tab->maybeClose());
        QCOMPARE(couldCommit, std::optional<bool>(false));
    }

    void columnWidths()
    {
        runSql("SELECT repeat('x', 400) AS a_very_long_column_name_for_a_narrow_value, "
               "1 AS n, to_jsonb(repeat('z', 400)) AS j");
        QCOMPARE(model()->rowCount(), 1);
        QTableView *table = m_tab->resultPanel()->results()->table();
        QHeaderView *header = table->horizontalHeader();
        QCOMPARE(model()->columnCount(), 3);
        for (int c = 0; c < model()->columnCount(); ++c) {
            // The header's text is never cut off, and no column hogs the view.
            const QString name = model()->headerData(c, Qt::Horizontal).toString();
            QVERIFY2(table->columnWidth(c) >= header->fontMetrics().horizontalAdvance(name),
                     qPrintable(QStringLiteral("column %1 is too narrow for its name").arg(c)));
            QVERIFY(table->columnWidth(c) <= 600);
        }
        // Long values are cut off at the content limit, and the long name
        // makes its own column wider than the number under it.
        QVERIFY(table->columnWidth(0) <= 400);
        QVERIFY(table->columnWidth(2) <= 400);
        QVERIFY(table->columnWidth(0) > table->columnWidth(1));
    }

    void viewModes()
    {
        runSql("SELECT i AS n, repeat('x', i) AS name FROM generate_series(1, 3) i");
        ResultView *view = m_tab->resultPanel()->results();
        QCOMPARE(view->viewMode(), ResultView::ViewMode::Grid);
        QVERIFY(view->table()->isVisibleTo(view));

        // Text: the same rows as an ASCII table, ready to copy out.
        view->setViewMode(ResultView::ViewMode::Text);
        QVERIFY(view->textView()->isVisibleTo(view));
        const QString text = view->textView()->text();
        QVERIFY(text.contains(QLatin1String("n | name")));
        QVERIFY(text.contains(QLatin1String("3 | xxx")));

        // Record: one row, its columns under each other.
        view->setViewMode(ResultView::ViewMode::Record);
        QVERIFY(view->recordView()->isVisibleTo(view));
        QAbstractItemModel *record = view->recordView()->model();
        QCOMPARE(record->rowCount(), 2);
        QCOMPARE(record->index(0, 0).data().toString(), QStringLiteral("n"));
        QCOMPARE(record->index(0, 1).data().toString(), QStringLiteral("1"));
        QCOMPARE(record->index(1, 1).data().toString(), QStringLiteral("x"));

        // It follows the grid's row, and the arrows move it.
        view->table()->setCurrentIndex(model()->index(2, 0));
        QCOMPARE(record->index(1, 1).data().toString(), QStringLiteral("xxx"));

        view->setViewMode(ResultView::ViewMode::Grid);
        QVERIFY(view->table()->isVisibleTo(view));

        // Alt+drag territory: a block of the text view is one column of the
        // table, so a single column can be copied out.
        view->setViewMode(ResultView::ViewMode::Text);
        ResultTextView *textView = view->textView();
        const QString rendered = textView->text();
        const qsizetype nameColumn = rendered.indexOf(QLatin1String("name"));
        QVERIFY(nameColumn > 0);
        const qsizetype lastLine = rendered.lastIndexOf(QLatin1Char('\n'), -2) + 1;
        textView->selectBlock(nameColumn, lastLine + nameColumn + 3);
        QCOMPARE(textView->selection(), QStringLiteral("nam\n---\nx\nxx\nxxx\n"));

        // A new query re-renders the text view rather than keeping the old.
        view->setViewMode(ResultView::ViewMode::Text);
        runSql("SELECT 'fresh' AS word");
        QVERIFY(view->textView()->text().contains(QLatin1String("fresh")));
        QVERIFY(!view->textView()->text().contains(QLatin1String("xxx")));
    }

    void editPaletteToggles()
    {
        ResultView *view = m_tab->resultPanel()->results();
        QToolButton *toggle = view->editToggle();

        // A query nothing can be written back to: no editing tools at all.
        runSql("SELECT 1 AS n");
        QVERIFY(!toggle->isEnabled());
        QVERIFY(!view->editBar()->isVisibleTo(view));

        runSql("CREATE TEMP TABLE palette (id int PRIMARY KEY, note text)");
        runSql("INSERT INTO palette VALUES (1, 'one')");
        runSql("SELECT * FROM palette");
        QTRY_VERIFY(model()->isEditable());
        QVERIFY(toggle->isEnabled());
        QVERIFY(!view->editBar()->isVisibleTo(view)); // Out of the way until asked for.

        toggle->click();
        QVERIFY(view->editBar()->isVisibleTo(view));
        toggle->click();
        QVERIFY(!view->editBar()->isVisibleTo(view));

        // An unsaved change brings it back: Save and Discard must be reachable.
        QVERIFY(model()->setData(model()->index(0, 1), QStringLiteral("two")));
        QVERIFY(toggle->isChecked());
        QVERIFY(view->editBar()->isVisibleTo(view));
        model()->discardChanges();

        // And it goes away again with a read-only result.
        runSql("SELECT 1 AS n");
        QVERIFY(!toggle->isEnabled());
        QVERIFY(!toggle->isChecked());
        QVERIFY(!view->editBar()->isVisibleTo(view));
    }

    void modeTabsSwitchViews()
    {
        runSql("SELECT 1 AS n");
        ResultView *view = m_tab->resultPanel()->results();
        QCOMPARE(view->modeTabs()->count(), 3);
        view->modeTabs()->setCurrentIndex(1);
        QCOMPARE(view->viewMode(), ResultView::ViewMode::Text);
        QVERIFY(view->textView()->isVisibleTo(view));
        view->setViewMode(ResultView::ViewMode::Grid);
        QCOMPARE(view->modeTabs()->currentIndex(), 0);
    }

    void exportsSelectedRows()
    {
        runSql("SELECT i AS n FROM generate_series(1, 5) i");
        ResultView *view = m_tab->resultPanel()->results();
        QCOMPARE(model()->rowCount(), 5);
        QVERIFY(view->allRowsFetched());

        // Rows 2 and 4, picked in the grid.
        QItemSelectionModel *selection = view->table()->selectionModel();
        selection->select(model()->index(1, 0),
                          QItemSelectionModel::Select | QItemSelectionModel::Rows);
        selection->select(model()->index(3, 0),
                          QItemSelectionModel::Select | QItemSelectionModel::Rows);
        QCOMPARE(view->selectedRows(), (std::vector<int> {1, 3}));

        catalog::ExportOptions options = view->exportOptions(catalog::ExportFormat::Csv);
        options.rows = view->selectedRows();
        QCOMPARE(catalog::exportRows(model()->rows(), options), QStringLiteral("n\n2\n4\n"));

        // Copy takes the selection too, and puts it on the clipboard.
        view->copyAs(catalog::ExportFormat::Csv);
        QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("n\n2\n4\n"));

        // With nothing selected it is the whole result again.
        selection->clearSelection();
        view->copyAs(catalog::ExportFormat::Csv);
        QCOMPARE(QGuiApplication::clipboard()->text(), QStringLiteral("n\n1\n2\n3\n4\n5\n"));
    }

    void exportsAllRowsBeyondTheLimit()
    {
        // The grid stops at the row limit, checked once per chunk of 1000
        // rows, so the query has to be bigger than one chunk.
        // Rows have to trickle in for the limit's cancel to land before the
        // query is over: a millisecond each, and chunks of 1000.
        m_tab->setRowLimit(2);
        runSql("SELECT i AS n FROM generate_series(1, 1500) i WHERE pg_sleep(0.001)::text = ''");
        ResultView *view = m_tab->resultPanel()->results();
        QVERIFY2(model()->rowCount() < 1500, qPrintable(QString::number(model()->rowCount())));
        QVERIFY(!view->allRowsFetched()); // So "all rows" runs it again.

        const QString path = m_dir.filePath(QStringLiteral("all.csv"));
        catalog::ExportOptions options = view->exportOptions(catalog::ExportFormat::Csv);
        Q_EMIT view->exportAllRequested(options, path);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 20'000));

        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        const QStringList lines = QString::fromUtf8(file.readAll()).split(QLatin1Char('\n'));
        QCOMPARE(lines.first(), QStringLiteral("n")); // One header, not one per chunk.
        QCOMPARE(lines.value(1), QStringLiteral("1"));
        QCOMPARE(lines.value(1500), QStringLiteral("1500"));
        QCOMPARE(lines.value(1501), QString()); // Nothing after the last row.
        QVERIFY2(messages().contains(QLatin1String("Exported 1500 rows")), qPrintable(messages()));

        // A JSON array is one, across the chunks the rows came in.
        const QString json = m_dir.filePath(QStringLiteral("all.json"));
        Q_EMIT view->exportAllRequested(view->exportOptions(catalog::ExportFormat::Json), json);
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 20'000));
        QFile jsonFile(json);
        QVERIFY(jsonFile.open(QIODevice::ReadOnly));
        QJsonParseError error;
        const QJsonDocument document = QJsonDocument::fromJson(jsonFile.readAll(), &error);
        QCOMPARE(error.error, QJsonParseError::NoError);
        QCOMPARE(document.array().size(), 1500);
        QCOMPARE(document.array().last().toObject().value(QLatin1String("n")).toInt(), 1500);

        // The grid itself is untouched by the export.
        QVERIFY(model()->rowCount() < 1500);
        m_tab->setRowLimit(1000);
    }

    void exportsRows()
    {
        runSql("SELECT i AS n, 'it''s' AS t FROM generate_series(1, 2) i");
        ResultView *view = m_tab->resultPanel()->results();
        const QString path = m_dir.filePath(QStringLiteral("rows.csv"));
        QString error;
        QVERIFY2(view->exportTo(view->exportOptions(catalog::ExportFormat::Csv), path, &error),
                 qPrintable(error));
        QFile file(path);
        QVERIFY(file.open(QIODevice::ReadOnly));
        QCOMPARE(QString::fromUtf8(file.readAll()), QStringLiteral("n,t\n1,it's\n2,it's\n"));

        // SQL exports name the table the rows came from, when it is known.
        runSql("CREATE TEMP TABLE export_target (id int PRIMARY KEY, note text)");
        runSql("INSERT INTO export_target VALUES (1, 'one')");
        runSql("SELECT * FROM export_target");
        QTRY_VERIFY(model()->isEditable());
        const QString sql = catalog::exportRows(
            model()->rows(), view->exportOptions(catalog::ExportFormat::SqlInsert));
        QVERIFY2(sql.contains(QLatin1String("INSERT INTO ")), qPrintable(sql));
        QVERIFY2(sql.contains(QLatin1String("export_target (id, note) VALUES (1, 'one');")),
                 qPrintable(sql));
    }

    void transactionActions()
    {
        auto action = [&](const char *text) {
            for (QAction *a : m_tab->actions())
                if (a->text().remove(QLatin1Char('&')) == QLatin1String(text))
                    return a;
            return static_cast<QAction *>(nullptr);
        };
        QAction *begin = action("Begin");
        QAction *commit = action("Commit");
        QAction *rollback = action("Rollback");
        QVERIFY(begin && commit && rollback);
        auto enabled = [&] {
            return QList<bool> {begin->isEnabled(), commit->isEnabled(), rollback->isEnabled()};
        };
        auto wait = [&] { QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000)); };
        QCOMPARE(enabled(), (QList<bool> {true, false, false}));
        QLabel *indicator = m_tab->transactionIndicator();
        QVERIFY(!indicator->isEnabled());
        QVERIFY(indicator->toolTip().contains(QLatin1String("Not in transaction")));
        QVERIFY(!indicator->pixmap().isNull());

        // Results on show stay there.
        runSql("SELECT 42");
        begin->trigger();
        QVERIFY(m_tab->isRunning());
        QCOMPARE(enabled(), (QList<bool> {false, false, false}));
        wait();
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_INTRANS);
        QCOMPARE(enabled(), (QList<bool> {false, true, true}));
        QCOMPARE(model()->index(0, 0).data().toString(), QStringLiteral("42"));
        QVERIFY(indicator->isEnabled());
        QVERIFY(indicator->toolTip().contains(QLatin1String("In transaction")));

        runSql("CREATE TABLE tx_toolbar (i int)");
        commit->trigger();
        wait();
        QCOMPARE(m_tab->connection()->transactionStatus(), PQTRANS_IDLE);
        QCOMPARE(enabled(), (QList<bool> {true, false, false}));
        QCOMPARE(tableCount("tx_toolbar"), 1);
        QVERIFY(messages().contains(QLatin1String("Committed.")));

        // Statements typed in the editor count the same.
        runSql("BEGIN");
        QCOMPARE(enabled(), (QList<bool> {false, true, true}));
        runSql("DROP TABLE tx_toolbar");
        runSql("SELECT 1/0");
        QCOMPARE(enabled(), (QList<bool> {false, false, true})); // Failed: only roll back.
        QVERIFY(indicator->isEnabled());
        QVERIFY(indicator->toolTip().contains(QLatin1String("failed")));
        rollback->trigger();
        wait();
        QCOMPARE(enabled(), (QList<bool> {true, false, false}));
        QCOMPARE(tableCount("tx_toolbar"), 1);
        runSql("DROP TABLE tx_toolbar");

        m_tab->setSession(nullptr);
        QCOMPARE(enabled(), (QList<bool> {false, false, false}));
        QVERIFY(!indicator->isEnabled());
    }

    void sessionCountsBusyEditors()
    {
        QCOMPARE(m_session->busyConnections(), 0);
        runSql("BEGIN");
        QCOMPARE(m_session->busyConnections(), 1);
        runSql("ROLLBACK");
        QCOMPARE(m_session->busyConnections(), 0);
        m_tab.reset();
        QCOMPARE(m_session->busyConnections(), 0); // A closed editor is forgotten.
    }

    void disconnectAsksAboutTransactions()
    {
        QSettings settings(m_dir.filePath(QStringLiteral("disconnect.ini")), QSettings::IniFormat);
        config::ConnectionProfile profile = m_server->profile;
        config::ProfileStore(settings).save(profile);
        config::PasswordStore passwords(settings, false);
        bool written = false;
        passwords.write(profile.id, config::PasswordStore::Secret::Postgres, m_server->password,
                        this, [&](bool) { written = true; });
        QTRY_VERIFY(written);
        ConnectionBrowser browser(settings, false);
        browser.connectProfile(profile.id);
        QTRY_COMPARE(browser.connectedSessions().size(), size_t(1));
        Session *session = browser.connectedSessions().front();

        EditorPage editor(&browser, QStringLiteral("Tx"));
        editor.setSession(session);
        QTRY_COMPARE(editor.connection()->state(), pg::Connection::State::Ready);
        editor.editor()->setText(QStringLiteral("BEGIN"));
        editor.run();
        QVERIFY(QTest::qWaitFor([&] { return !editor.isRunning(); }, 10'000));

        QString asked;
        bool answer = false;
        browser.setConfirm([&](const QString &question) {
            asked = question;
            return answer;
        });
        QVERIFY(!browser.disconnectProfile(profile.id));
        QVERIFY(asked.contains(QLatin1String("1 editor")));
        QCOMPARE(browser.connectedSessions().size(), size_t(1));
        QCOMPARE(editor.connection()->transactionStatus(), PQTRANS_INTRANS);

        answer = true;
        QVERIFY(browser.disconnectProfile(profile.id));
        QVERIFY(browser.connectedSessions().empty());
        QCOMPARE(editor.connection()->state(), pg::Connection::State::Disconnected);
    }

    void resultPageHasOwnConnection()
    {
        QStandardPaths::setTestModeEnabled(true);
        MainWindow w;
        ResultPage *page
            = w.showResult(m_session.get(), QStringLiteral("Slow"), "SELECT pg_sleep(30)");
        QVERIFY(page->connection());
        QVERIFY(page->connection() != m_session->runner()->connection());
        QTRY_VERIFY(page->results()->isRunning());

        // The shared connection is not held up meanwhile.
        bool done = false;
        m_session->runner()->run("SELECT 1", this, [&](const pg::QueryOutcome &) { done = true; });
        QTRY_VERIFY_WITH_TIMEOUT(done, 5'000);

        // Stop cancels it.
        page->results()->stop();
        QTRY_VERIFY_WITH_TIMEOUT(!page->results()->isRunning(), 5'000);

        // Disconnecting the session closes the page's connection.
        auto session = std::make_unique<Session>(m_server->profile,
                                                 Session::Credentials {m_server->password, {}});
        session->open();
        QTRY_COMPARE(session->state(), Session::State::Connected);
        ResultPage *other = w.showResult(session.get(), QStringLiteral("One"), "SELECT 1");
        QTRY_COMPARE(other->results()->model()->rowCount(), 1);
        session->close();
        QCOMPARE(other->connection()->state(), pg::Connection::State::Disconnected);
    }

private:
    void runSql(const char *sql)
    {
        setText(sql);
        runAndWait();
        m_tab->editor()->setModified(false); // No "save the script?" in the way.
    }

    int tableCount(const char *name)
    {
        setText((QByteArray("SELECT count(*) FROM pg_class WHERE relname = '") + name + "'")
                    .constData());
        runAndWait();
        return model()->index(0, 0).data().toInt();
    }

    void setText(const char *text)
    {
        m_tab->editor()->setText(QString::fromUtf8(text));
        m_tab->editor()->setCursorPosition(0);
    }

    qsizetype find(const char *text) const { return m_tab->editor()->utf8Text().indexOf(text); }

    void cursorAt(const char *text) { m_tab->editor()->setCursorPosition(find(text)); }

    void runAndWait()
    {
        m_tab->run();
        QVERIFY(QTest::qWaitFor([&] { return !m_tab->isRunning(); }, 10'000));
    }

    int tabNamed(ObjectPage *page, const QString &title) const
    {
        for (int tab = 0; tab < page->tabs()->count(); ++tab) {
            if (page->tabs()->tabText(tab) == title)
                return tab;
        }
        return -1;
    }

    // The point in the viewport at a byte position in the script.
    QPointF pointAt(SqlEditor *editor, qsizetype position) const
    {
        return QPointF(
            qreal(editor->SendScintilla(QsciScintilla::SCI_POINTXFROMPOSITION, 0UL, position))
                + 2.0,
            qreal(editor->SendScintilla(QsciScintilla::SCI_POINTYFROMPOSITION, 0UL, position))
                + 2.0);
    }

    void moveTo(SqlEditor *editor, qsizetype position, Qt::KeyboardModifiers modifiers)
    {
        const QPointF at = pointAt(editor, position);
        QWidget *viewport = editor->viewport();
        QMouseEvent move(QEvent::MouseMove, at, viewport->mapToGlobal(at), Qt::NoButton,
                         Qt::NoButton, modifiers);
        QCoreApplication::sendEvent(viewport, &move);
    }

    // A mouse click at a byte position in the script; releaseAt < 0 lets go
    // where it was pressed, anything else drags there first.
    void clickAt(SqlEditor *editor, qsizetype position, Qt::KeyboardModifiers modifiers,
                 qsizetype releaseAt = -1)
    {
        const QPointF at = pointAt(editor, position);
        const QPointF to = releaseAt < 0 ? at : pointAt(editor, releaseAt);
        QWidget *viewport = editor->viewport();
        QMouseEvent press(QEvent::MouseButtonPress, at, viewport->mapToGlobal(at), Qt::LeftButton,
                          Qt::LeftButton, modifiers);
        QCoreApplication::sendEvent(viewport, &press);
        QMouseEvent release(QEvent::MouseButtonRelease, to, viewport->mapToGlobal(to),
                            Qt::LeftButton, Qt::NoButton, modifiers);
        QCoreApplication::sendEvent(viewport, &release);
    }

    unsigned int extensionOid()
    {
        runSql("SELECT oid FROM pg_extension WHERE extname = 'plpgsql'");
        return model()->index(0, 0).data().toString().toUInt();
    }

    ResultModel *model() const { return m_tab->resultPanel()->results()->model(); }
    QString messages() const { return m_tab->resultPanel()->messages()->toPlainText(); }

    std::optional<TestServer> m_server;
    QTemporaryDir m_dir;
    std::optional<QSettings> m_settings;
    std::unique_ptr<ConnectionBrowser> m_browser;
    std::unique_ptr<Session> m_session;
    std::unique_ptr<EditorPage> m_tab;
};

QTEST_MAIN(TestEditorPage)
#include "tst_editorpage.moc"
