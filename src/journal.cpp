#include "journal.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSemaphore>

#include <fcntl.h>
#include <sqlite3.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// A statement made, bound, stepped and freed in one go.
struct Statement {
    sqlite3_stmt *statement = nullptr;
    Statement(sqlite3 *db, const char *sql) { sqlite3_prepare_v2(db, sql, -1, &statement, nullptr); }
    ~Statement() { sqlite3_finalize(statement); }
    Statement &bind(int i, const QString &value) {
        const QByteArray utf8 = value.toUtf8();
        sqlite3_bind_text(statement, i, utf8.constData(), int(utf8.size()), SQLITE_TRANSIENT);
        return *this;
    }
    Statement &bind(int i, qint64 value) {
        sqlite3_bind_int64(statement, i, value);
        return *this;
    }
    bool step() { return statement && sqlite3_step(statement) == SQLITE_ROW; }
    // A write: true once it is done.
    bool run() {
        const int rc = statement ? sqlite3_step(statement) : SQLITE_ERROR;
        return rc == SQLITE_DONE || rc == SQLITE_ROW;
    }
    // With its length: an S3 path may hold Airlift's NUL marker.
    QString text(int i) const {
        const char *bytes = reinterpret_cast<const char *>(sqlite3_column_text(statement, i));
        return QString::fromUtf8(bytes, sqlite3_column_bytes(statement, i));
    }
    qint64 number(int i) const { return sqlite3_column_int64(statement, i); }
};

} // namespace

Journal::Journal(const QString &path, QObject *parent) : QObject(parent) {
    m_thread.setObjectName(QStringLiteral("airlift-journal"));
    m_worker = new QObject;
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    m_thread.start();
    post([this, path](sqlite3 *) {
        const QString folder = QFileInfo(path).absolutePath();
        QDir().mkpath(folder);
        ::chmod(QFile::encodeName(folder).constData(), 0700);
        // Made 0600 before SQLite opens it; the WAL files take its mode.
        const int fd = ::open(QFile::encodeName(path).constData(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0)
            ::close(fd);
        if (sqlite3_open_v2(QFile::encodeName(path).constData(), &m_db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr)
            != SQLITE_OK) {
            sqlite3_close(m_db);
            m_db = nullptr;
            return;
        }
        sqlite3_busy_timeout(m_db, 2000);
        sqlite3_exec(m_db,
                     "PRAGMA journal_mode=WAL;"
                     "PRAGMA synchronous=NORMAL;"
                     "CREATE TABLE IF NOT EXISTS batch (id TEXT PRIMARY KEY, conflict INTEGER NOT NULL DEFAULT 0);"
                     "CREATE TABLE IF NOT EXISTS transfer ("
                     " id TEXT PRIMARY KEY, batch TEXT NOT NULL, position INTEGER NOT NULL, kind INTEGER NOT NULL,"
                     " source TEXT NOT NULL, source_path TEXT NOT NULL, dest TEXT NOT NULL, dest_path TEXT NOT NULL,"
                     " state INTEGER NOT NULL, size INTEGER NOT NULL, modified INTEGER NOT NULL, partial TEXT NOT NULL,"
                     " checkpoint INTEGER NOT NULL, conflict INTEGER NOT NULL, note TEXT NOT NULL,"
                     " attempts INTEGER NOT NULL, error TEXT NOT NULL, parent TEXT NOT NULL);",
                     nullptr, nullptr, nullptr);
        // Added after the first journals were written; fails harmlessly
        // once the column is there.
        sqlite3_exec(m_db, "ALTER TABLE transfer ADD COLUMN version TEXT NOT NULL DEFAULT ''", nullptr, nullptr, nullptr);
    });
}

Journal::~Journal() {
    // Waited for: quit() can stop the thread before a queued close runs.
    QSemaphore closed;
    post([this, &closed](sqlite3 *db) {
        sqlite3_close(db);
        m_db = nullptr;
        closed.release();
    });
    closed.acquire();
    m_thread.quit();
    m_thread.wait();
}

void Journal::post(std::function<void(sqlite3 *)> work) {
    QMetaObject::invokeMethod(
        m_worker,
        [this, work = std::move(work)] {
            work(m_db);
        },
        Qt::QueuedConnection);
}

void Journal::write(std::function<bool(sqlite3 *)> work) {
    post([this, work = std::move(work)](sqlite3 *db) {
        // Said once: the transfers go on, but won't carry on after a restart.
        if ((!db || !work(db)) && !m_failed.exchange(true))
            QMetaObject::invokeMethod(this, &Journal::failed, Qt::QueuedConnection);
    });
}

void Journal::flush() {
    QSemaphore done;
    post([&done](sqlite3 *) { done.release(); });
    done.acquire();
}

void Journal::load(std::function<void(const QList<JournalRow> &, const QHash<QString, int> &)> done) {
    post([this, done = std::move(done)](sqlite3 *db) {
        QList<JournalRow> rows;
        QHash<QString, int> batches;
        if (db) {
            Statement select(db, "SELECT id, batch, position, kind, source, source_path, dest, dest_path, state, size,"
                                 " modified, partial, checkpoint, conflict, note, attempts, error, parent, version"
                                 " FROM transfer ORDER BY position");
            while (select.step()) {
                JournalRow row;
                row.id = select.text(0);
                row.batch = select.text(1);
                row.position = int(select.number(2));
                row.kind = int(select.number(3));
                row.source = select.text(4);
                row.sourcePath = select.text(5);
                row.dest = select.text(6);
                row.destPath = select.text(7);
                row.state = int(select.number(8));
                row.size = select.number(9);
                row.modified = select.number(10);
                row.partial = select.text(11);
                row.checkpoint = select.number(12);
                row.conflict = int(select.number(13));
                row.note = select.text(14);
                row.attempts = int(select.number(15));
                row.error = select.text(16);
                row.version = select.text(18);
                row.parent = select.text(17);
                rows << row;
            }
            Statement batch(db, "SELECT id, conflict FROM batch");
            while (batch.step())
                batches.insert(batch.text(0), int(batch.number(1)));
        }
        QMetaObject::invokeMethod(this, [done, rows, batches] { done(rows, batches); }, Qt::QueuedConnection);
    });
}

void Journal::save(const JournalRow &row) {
    write([row](sqlite3 *db) {
        return Statement(db, "INSERT OR REPLACE INTO transfer (id, batch, position, kind, source, source_path, dest, dest_path,"
                      " state, size, modified, partial, checkpoint, conflict, note, attempts, error, parent, version)"
                      " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18, ?19)")
            .bind(1, row.id)
            .bind(2, row.batch)
            .bind(3, qint64(row.position))
            .bind(4, qint64(row.kind))
            .bind(5, row.source)
            .bind(6, row.sourcePath)
            .bind(7, row.dest)
            .bind(8, row.destPath)
            .bind(9, qint64(row.state))
            .bind(10, row.size)
            .bind(11, row.modified)
            .bind(12, row.partial)
            .bind(13, row.checkpoint)
            .bind(14, qint64(row.conflict))
            .bind(15, row.note)
            .bind(16, qint64(row.attempts))
            .bind(17, row.error)
            .bind(18, row.parent)
            .bind(19, row.version)
            .run();
    });
}

void Journal::checkpoint(const QString &id, const QString &partial, qint64 checkpoint, qint64 size, qint64 modified,
                         const QString &version) {
    write([=](sqlite3 *db) {
        return Statement(db, "UPDATE transfer SET partial = ?2, checkpoint = ?3, size = ?4, modified = ?5, version = ?6 WHERE id = ?1")
            .bind(1, id)
            .bind(2, partial)
            .bind(3, checkpoint)
            .bind(4, size)
            .bind(5, modified)
            .bind(6, version)
            .run();
    });
}

void Journal::remove(const QStringList &ids) {
    write([ids](sqlite3 *db) {
        bool ok = sqlite3_exec(db, "BEGIN", nullptr, nullptr, nullptr) == SQLITE_OK;
        for (const QString &id : ids)
            ok = Statement(db, "DELETE FROM transfer WHERE id = ?1").bind(1, id).run() && ok;
        return sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) == SQLITE_OK && ok;
    });
}

void Journal::saveBatch(const QString &id, int conflict) {
    write([id, conflict](sqlite3 *db) {
        return Statement(db, "INSERT OR REPLACE INTO batch (id, conflict) VALUES (?1, ?2)").bind(1, id).bind(2, qint64(conflict)).run();
    });
}

void Journal::removeBatch(const QString &id) {
    write([id](sqlite3 *db) { return Statement(db, "DELETE FROM batch WHERE id = ?1").bind(1, id).run(); });
}
