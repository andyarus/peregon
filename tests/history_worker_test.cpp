#include "history_worker.hpp"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QSemaphore>
#include <QTemporaryDir>

#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {
using namespace peregon;
using namespace std::chrono_literals;

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "history_worker_test.cpp:%d: %s\n", __LINE__, #condition); \
    std::exit(EXIT_FAILURE); \
} } while (false)

void until(auto done)
{
    QDeadlineTimer deadline(10000);
    while (!done() && !deadline.hasExpired()) {
        QCoreApplication::processEvents();
        QThread::msleep(1);
    }
    CHECK(done());
}

Event entry(unsigned n)
{
    return {{}, n, 1, UtcTime{}, n, EventType::connected, FrameFacts{0, 60, false}};
}

void queue(const QString &file)
{
    QSemaphore paused, resume;
    int inserts = 0;
    bool opened = false;
    std::vector<std::uint64_t> results;
    std::vector<std::uint64_t> reads;
    auto *owner = QThread::currentThread();
    HistoryCallbacks callbacks;
    callbacks.opened = [&](QString error) {
        CHECK(QThread::currentThread() == owner && error.isEmpty());
        opened = true;
    };
    callbacks.written = [&](Event e, QString error) {
        CHECK(QThread::currentThread() == owner);
        CHECK(error.isEmpty() == (e.sequence != 1));
        results.push_back(e.sequence);
    };
    callbacks.page = [&](HistoryPage page) {
        CHECK(QThread::currentThread() == owner);
        CHECK(page.error.empty() && page.rows.empty() && results.size() == 1);
        reads.push_back(page.request.number);
    };
    HistoryWorker worker(file, callbacks, [&](WriteStep step) {
        CHECK(QThread::currentThread() != owner);
        if (step == WriteStep::inserted && ++inserts <= 2) {
            paused.release();
            CHECK(resume.tryAcquire(1, 10000));
            return inserts != 1;
        }
        return true;
    });
    worker.start();
    until([&] { return opened; });
    CHECK(worker.enqueue(entry(1)));
    CHECK(paused.tryAcquire(1, 5000));
    for (unsigned n = 2; n <= 257; ++n)
        CHECK(worker.enqueue(entry(n)));
    CHECK(!worker.enqueue(entry(258)));
    worker.request(HistoryRequest{1, 1, {}});
    worker.request(HistoryRequest{2, 2, {}});
    resume.release();
    CHECK(paused.tryAcquire(1, 5000));
    until([&] { return !reads.empty(); });
    CHECK(reads.front() == 2);
    CHECK(worker.enqueue(entry(259)) && !worker.enqueue(entry(260)));
    worker.request(HistoryRequest{3, 3, {}});
    worker.finishWrites();
    CHECK(!worker.enqueue(entry(261)) && !worker.isFinished());
    resume.release();
    // One write in flight and 256 queued, each with its own synchronous commit.
    // Bound inactivity between replies. CTest bounds the entire capacity test.
    while (results.size() < 258) {
        const auto previous = results.size();
        until([&] { return results.size() > previous; });
    }
    CHECK(worker.wait(10000));
    QCoreApplication::processEvents();
    CHECK(results.size() == 258 && reads.size() == 1 && results.back() == 259);
    for (unsigned n = 1; n <= 257; ++n)
        CHECK(results[n - 1] == n);
    HistoryStore store;
    CHECK(store.open(file).isEmpty());
    std::optional<std::int64_t> before;
    int count = 0;
    for (;;) {
        const auto page = store.read({1, 1, before});
        CHECK(page.error.empty());
        for (const auto &row : page.rows) {
            CHECK(row.event.sequence == (count ? 258 - count : 259));
            ++count;
        }
        if (page.rows.size() < history_page_size)
            break;
        before = page.rows.back().id;
    }
    CHECK(count == 257);
}

void closeDuringLastWrite(const QString &file)
{
    QSemaphore paused, resume;
    bool opened = false;
    int written = 0;
    HistoryCallbacks callbacks;
    callbacks.opened = [&](QString error) { CHECK(error.isEmpty()); opened = true; };
    callbacks.written = [&](Event e, QString error) {
        CHECK(error.isEmpty() && e.sequence == 1);
        ++written;
    };
    HistoryWorker worker(file, callbacks, [&](WriteStep step) {
        if (step == WriteStep::inserted) {
            paused.release();
            CHECK(resume.tryAcquire(1, 5000));
        }
        return true;
    });
    worker.start();
    until([&] { return opened; });
    CHECK(worker.enqueue(entry(1)) && paused.tryAcquire(1, 5000));
    worker.finishWrites();
    CHECK(!worker.isFinished() && written == 0);
    resume.release();
    CHECK(worker.wait(5000));
    until([&] { return written == 1; });
}

void unavailable(const QString &file)
{
    bool failed = false;
    HistoryCallbacks callbacks;
    callbacks.opened = [&](QString error) { failed = !error.isEmpty(); };
    HistoryWorker worker(file, callbacks);
    worker.start();
    until([&] { return failed; });
    CHECK(!worker.enqueue(entry(1)) && worker.wait(5000));
}

} // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    QTemporaryDir dir;
    CHECK(dir.isValid());
    unavailable(dir.path());
    queue(dir.filePath(QStringLiteral("queue.db")));
    closeDuringLastWrite(dir.filePath(QStringLiteral("close.db")));
}
