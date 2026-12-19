#include "panel_run.hpp"

#include <QDeadlineTimer>
#include <QGuiApplication>
#include <QQuickItem>
#include <QSemaphore>
#include <QSGRendererInterface>
#include <QTemporaryDir>
#include <QTest>
#include <QUdpSocket>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>

namespace {
using namespace peregon;
using namespace std::chrono_literals;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "panel_history_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

void until(auto done)
{
    QDeadlineTimer deadline(8000);
    while (!done() && !deadline.hasExpired())
        QTest::qWait(5);
    CHECK(done());
}

QQuickItem *findItem(QQuickItem *item, const QString &name)
{
    if (!item || item->objectName() == name)
        return item;
    for (auto *child : item->childItems())
        if (auto *found = findItem(child, name))
            return found;
    return nullptr;
}

QQuickItem *item(PanelRun &run, const char *name)
{
    return findItem(run.window().scene().rootObject(), QString::fromLatin1(name));
}

QString text(PanelRun &run, const char *name)
{
    auto *label = item(run, name);
    return label && label->isVisible() ? label->property("text").toString() : QString{};
}

void press(PanelRun &run, const char *name)
{
    auto *target = item(run, name);
    CHECK(target && target->isVisible() && target->isEnabled());
    const auto point = target->mapToScene({target->width() / 2, target->height() / 2}).toPoint();
    QTest::mouseClick(&run.window(), Qt::LeftButton, Qt::NoModifier, point);
}

void start(PanelRun &run)
{
    run.start();
    until([&] { return run.port() && run.window().transfers() > 0; });
    CHECK(text(run, "status") == QStringLiteral("Ожидание данных"));
}

void sendFrame(PanelRun &run, unsigned index)
{
    // Session 1, limit 60, doors closed. Connected, over limit, back below limit.
    static const char *packets[]{
        "50470100000000010226003c000002080c1c001e0001f684",
        "50470100000000020262003c000002080c1c001e00014adc",
        "5047010000000003024e003c000002080c1c001e0001c7bf"};
    const QString speeds[]{QStringLiteral("55,0"), QStringLiteral("61,0"), QStringLiteral("59,0")};
    QUdpSocket sender;
    auto packet = QByteArray::fromHex(packets[index]);
    CHECK(sender.writeDatagram(packet, QHostAddress::LocalHost, run.port()) == packet.size());
    until([&] { return text(run, "speed") == speeds[index]; });
}

void closeWithPending(const QString &file, bool fail, bool second)
{
    QSemaphore blocked, resume;
    std::atomic<int> commits{};
    int inserts = 0;
    InputTime now{};
    PanelRun run(1, {1}, file, 0, [&](WriteStep step) {
        if (step == WriteStep::committed)
            ++commits;
        if (step == WriteStep::inserted && ++inserts == 2) {
            blocked.release();
            CHECK(resume.tryAcquire(1, 15000));
            return !fail;
        }
        return true;
    }, [&] { return now; });
    start(run);
    sendFrame(run, 0);
    until([&] { return commits == 1; });
    now += 100ms;
    sendFrame(run, 1);
    CHECK(blocked.tryAcquire(1, 5000));
    now += 100ms;
    if (second)
        sendFrame(run, 2);
    run.window().close();
    CHECK(run.window().isVisible() && !run.port() && commits == 1);
    CHECK(!text(run, "shutdownStatus").isEmpty() && text(run, "speed").isEmpty());
    now += 1600ms;
    resume.release();
    if (fail) {
        until([&] { return run.window().finalStatusShown() && !text(run, "shutdownClose").isEmpty(); });
        CHECK(text(run, "shutdownUnsaved") == QStringLiteral("Несохранённых событий: 1"));
        run.window().close();
    }
    until([&] { return !run.window().isVisible(); });
    CHECK(commits == 2 + int(second) - int(fail));
    HistoryStore reader;
    CHECK(reader.open(file).isEmpty());
    const auto saved = reader.read({1, 1, {}});
    CHECK(saved.error.empty() && saved.rows.size() == std::size_t(commits.load()));
    CHECK(saved.rows.back().event.type == EventType::connected);
    if (!fail)
        CHECK(saved.rows[std::size_t(second)].event.type == EventType::speed_on);
    if (second)
        CHECK(saved.rows.front().event.type == EventType::speed_off);
}

void restart(const QString &file)
{
    PanelRun run(2, {2}, file, 0);
    start(run);
    press(run, "screenButton");
    CHECK(text(run, "latest").endsWith(QStringLiteral("—")));
    press(run, "historySource");
    until([&] { return text(run, "diagnosticEvent0").startsWith(QStringLiteral("#3 ")); });
    // The gesture must use the page actually transferred to the visible window.
    const auto transfers = run.window().transfers();
    press(run, "themeButton");
    until([&] { return run.window().transfers() > transfers; });
    press(run, "row1");
    CHECK(text(run, "cardTitle") == QStringLiteral("Превышение скорости"));
    CHECK(text(run, "cardOrigin").contains(QStringLiteral("Копия при чтении")));
    CHECK(text(run, "cardOrigin").contains(QStringLiteral("На момент события")));
    const auto key = text(run, "cardKey");
    CHECK(!key.isEmpty());
    press(run, "historyRefresh");
    until([&] { return text(run, "historyStatus") == QStringLiteral("Конец истории"); });
    CHECK(text(run, "cardKey") == key);
    press(run, "historySource");
    CHECK(text(run, "cardKey").isEmpty() && text(run, "diagnosticEvent0").isEmpty());
    run.window().close();
    until([&] { return !run.window().isVisible(); });
}

void combinedFailures(const QString &file)
{
    QSemaphore paused, release;
    int inserts = 0;
    std::atomic<int> commits{};
    bool ready = false;
    HistorySession session(file, [&](WriteStep step) {
        if (step == WriteStep::committed)
            ++commits;
        if (step == WriteStep::inserted && ++inserts == 1) {
            paused.release();
            CHECK(release.tryAcquire(1, 10000));
            return false;
        }
        return true;
    });
    QObject::connect(&session, &HistorySession::initialized, [&] { ready = true; });
    session.start();
    until([&] { return ready; });
    TripModel model(1, {4});
    model.onEvent([&](const Event &e) { session.record(e); });
    auto ingest = [&](unsigned n, unsigned speed, bool doors) {
        CHECK(model.ingest({n, 1, speed, 60, 0, 520, 3100, 30, doors},
                           InputTime{} + std::chrono::milliseconds{n}) == IngestResult::accepted);
    };
    ingest(0, 420, false);
    CHECK(paused.tryAcquire(1, 5000));
    for (unsigned n = 1; n <= 255; ++n)
        ingest(n, 420, n % 2);
    ingest(256, 610, false);
    CHECK(model.journal()[0].type == EventType::speed_on);
    CHECK(model.journal()[1].type == EventType::doors_off);
    CHECK(session.status().unsaved == 1);
    release.release();
    until([&] { return commits == 256 && session.status().unsaved == 2; });
    ingest(257, 590, false);
    session.shutdown();
    until([&] { return session.status().done; });
    CHECK(session.status().unsaved == 2 && commits == 257);
    CHECK(session.status().sqliteStatus.contains(QStringLiteral("Переполнение")));
    CHECK(session.status().sqliteStatus.contains(QStringLiteral("Ошибка записи")));
    HistoryStore reader;
    CHECK(reader.open(file).isEmpty());
    std::optional<std::int64_t> before;
    unsigned expected = 259;
    do {
        const auto page = reader.read({1, 1, before});
        CHECK(page.error.empty());
        for (const auto &row : page.rows) {
            CHECK(row.event.sequence == expected);
            expected = expected == 259 ? 257 : expected - 1;
        }
        if (page.rows.size() < history_page_size)
            break;
        before = page.rows.back().id;
    } while (expected > 0);
    CHECK(expected == 1);
}

void unavailable(const QString &directory)
{
    PanelRun run(1, {3}, directory, 0, {}, [] { return InputTime{}; });
    start(run);
    CHECK(text(run, "storageWarning").contains(QStringLiteral("недоступна")));
    for (unsigned n = 0; n < 3; ++n)
        sendFrame(run, n);
    press(run, "screenButton");
    CHECK(item(run, "historySource") && !item(run, "historySource")->isEnabled());
    CHECK(text(run, "diagnosticEvent0").startsWith(QStringLiteral("#3 ")));
    CHECK(text(run, "storageWarning").endsWith(QStringLiteral("3")));
    run.window().close();
    run.window().close(); // A second request before the final buffer is shown cannot acknowledge it.
    CHECK(run.window().isVisible());
    until([&] { return run.window().finalStatusShown() && !text(run, "shutdownClose").isEmpty(); });
    CHECK(text(run, "shutdownUnsaved") == QStringLiteral("Несохранённых событий: 3"));
    run.window().close();
    until([&] { return !run.window().isVisible(); });
}

} // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    app.setQuitOnLastWindowClosed(false);
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Software);
    QTemporaryDir dir;
    CHECK(dir.isValid());
    const auto file = dir.filePath(QStringLiteral("restart.db"));
    closeWithPending(file, false, true);
    restart(file);
    closeWithPending(dir.filePath(QStringLiteral("last.db")), false, false);
    closeWithPending(dir.filePath(QStringLiteral("failure.db")), true, true);
    combinedFailures(dir.filePath(QStringLiteral("overflow.db")));
    unavailable(dir.path());
}
