// SPDX-License-Identifier: LGPL-3.0-or-later
#pragma once

#include <QByteArray>
#include <QHash>
#include <deque>
#include <map>
#include <vector>

namespace Fio {

// One waiting line per key. Only the first job of each line is ever offered, oldest first,
// so neither adding a job nor looking for work walks a long line.
template <typename Job> class KeyedQueue {
public:
    enum class Answer { Keep, Take, Stop };

    bool isEmpty() const { return m_lines.isEmpty(); }
    void clear() {
        m_lines.clear();
        m_first.clear();
    }
    void append(const QByteArray &key, Job job) {
        auto &line = m_lines[key];
        if (line.empty())
            m_first.emplace(m_next, key);
        line.push_back({m_next++, std::move(job)});
    }
    // answer(job) decides about the first job of each line.
    template <typename Visitor> void visitFirst(Visitor answer) {
        for (auto it = m_first.begin(); it != m_first.end();) {
            const auto key = it->second;
            auto &line = m_lines[key];
            const auto job = line.front().job;
            const auto decision = answer(job);
            if (decision == Answer::Stop)
                return;
            if (decision == Answer::Take) {
                line.pop_front();
                it = m_first.erase(it);
                announceFirst(key);
            } else {
                ++it;
            }
        }
    }
    std::vector<Job> takeLine(const QByteArray &key) {
        return takeFrom(key, [](const Job &) { return true; });
    }
    // Lines in the order of their first jobs, each in its own order.
    template <typename Predicate> std::vector<Job> takeIf(Predicate wanted) {
        std::vector<Job> taken;
        const auto first = m_first;
        for (const auto &[number, key] : first)
            for (auto &job : takeFrom(key, wanted))
                taken.push_back(std::move(job));
        return taken;
    }

private:
    struct Waiting {
        quint64 number;
        Job job;
    };
    // The line's former first job must be out of m_first already.
    void announceFirst(const QByteArray &key) {
        const auto line = m_lines.constFind(key);
        if (line == m_lines.cend())
            return;
        if (line->empty())
            m_lines.erase(line);
        else
            m_first.emplace(line->front().number, key);
    }
    template <typename Predicate>
    std::vector<Job> takeFrom(const QByteArray &key, Predicate wanted) {
        std::vector<Job> taken;
        const auto line = m_lines.find(key);
        if (line == m_lines.end())
            return taken;
        m_first.erase(line->front().number);
        std::deque<Waiting> kept;
        for (auto &waiting : *line) {
            if (wanted(waiting.job))
                taken.push_back(std::move(waiting.job));
            else
                kept.push_back(std::move(waiting));
        }
        *line = std::move(kept);
        announceFirst(key);
        return taken;
    }

    quint64 m_next = 0;
    std::map<quint64, QByteArray> m_first;
    QHash<QByteArray, std::deque<Waiting>> m_lines;
};

} // namespace Fio
