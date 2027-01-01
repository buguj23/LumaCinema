#include "core/QueueTraversalPolicy.hpp"

#include <QRandomGenerator>

#include <algorithm>
#include <numeric>
#include <utility>

namespace luma {

namespace {

int defaultBoundedRng(int bound) {
    if (bound <= 1) return 0;
    return QRandomGenerator::global()->bounded(bound);
}

int remapMovedIndex(int idx, int fromIndex, int toIndex) {
    if (idx < 0) return idx;
    if (idx == fromIndex) return toIndex;
    if (fromIndex < idx && toIndex >= idx) return idx - 1;
    if (fromIndex > idx && toIndex <= idx) return idx + 1;
    return idx;
}

} // namespace

QueueTraversalPolicy::QueueTraversalPolicy(BoundedRng rng)
    : m_rng(std::move(rng)) {}

void QueueTraversalPolicy::setRng(BoundedRng rng) {
    m_rng = std::move(rng);
}

QString QueueTraversalPolicy::normalizeMode(const QString &mode) {
    if (mode == QLatin1String("one") || mode == QLatin1String("all") || mode == QLatin1String("shuffle")) {
        return mode;
    }
    return QStringLiteral("off");
}

int QueueTraversalPolicy::nextBounded(int bound) {
    if (bound <= 1) return 0;
    const int raw = m_rng ? m_rng(bound) : defaultBoundedRng(bound);
    const int mod = raw % bound;
    return mod < 0 ? mod + bound : mod;
}

void QueueTraversalPolicy::rebuildShuffleBag(int currentIndex, bool placeCurrentFirst, int avoidFirstIndex) {
    m_shuffleOrder.clear();
    m_shuffleCursor = -1;
    if (m_queueSize <= 0) {
        return;
    }

    m_shuffleOrder.resize(static_cast<size_t>(m_queueSize));
    std::iota(m_shuffleOrder.begin(), m_shuffleOrder.end(), 0);

    // Fisher-Yates shuffle
    for (int i = m_queueSize - 1; i > 0; --i) {
        const int j = nextBounded(i + 1);
        std::swap(m_shuffleOrder[static_cast<size_t>(i)], m_shuffleOrder[static_cast<size_t>(j)]);
    }

    if (placeCurrentFirst && currentIndex >= 0 && currentIndex < m_queueSize) {
        auto it = std::find(m_shuffleOrder.begin(), m_shuffleOrder.end(), currentIndex);
        if (it != m_shuffleOrder.end()) {
            std::iter_swap(m_shuffleOrder.begin(), it);
            m_shuffleCursor = 0;
            m_lastPlayedIndex = currentIndex;
        }
        return;
    }

    if (m_queueSize > 1 && avoidFirstIndex >= 0 && avoidFirstIndex < m_queueSize
        && m_shuffleOrder.front() == avoidFirstIndex) {
        const int swapPos = 1 + nextBounded(m_queueSize - 1);
        std::swap(m_shuffleOrder.front(), m_shuffleOrder[static_cast<size_t>(swapPos)]);
    }
}

void QueueTraversalPolicy::setMode(const QString &mode, int currentIndex) {
    const QString norm = normalizeMode(mode);
    if (m_mode == norm) {
        return;
    }
    m_mode = norm;
    if (m_mode == QLatin1String("shuffle")) {
        const bool hasCurrent = (currentIndex >= 0 && currentIndex < m_queueSize);
        rebuildShuffleBag(currentIndex, hasCurrent, -1);
    } else {
        m_shuffleOrder.clear();
        m_shuffleCursor = -1;
    }
}

void QueueTraversalPolicy::onQueueReset(int newSize, int currentIndex) {
    m_queueSize = std::max(0, newSize);
    m_shuffleOrder.clear();
    m_shuffleCursor = -1;
    m_lastPlayedIndex = (currentIndex >= 0 && currentIndex < m_queueSize) ? currentIndex : -1;

    if (m_mode == QLatin1String("shuffle") && m_queueSize > 0) {
        const bool hasCurrent = (currentIndex >= 0 && currentIndex < m_queueSize);
        rebuildShuffleBag(currentIndex, hasCurrent, -1);
    }
}

void QueueTraversalPolicy::onCurrentIndexSelected(int currentIndex) {
    if (currentIndex < 0 || currentIndex >= m_queueSize) {
        return;
    }
    m_lastPlayedIndex = currentIndex;
    if (m_mode != QLatin1String("shuffle")) {
        return;
    }
    if (static_cast<int>(m_shuffleOrder.size()) != m_queueSize) {
        rebuildShuffleBag(currentIndex, true, -1);
        return;
    }
    if (m_shuffleCursor >= 0 && m_shuffleCursor < m_queueSize
        && m_shuffleOrder[static_cast<size_t>(m_shuffleCursor)] == currentIndex) {
        return;
    }

    auto it = std::find(m_shuffleOrder.begin(), m_shuffleOrder.end(), currentIndex);
    if (it == m_shuffleOrder.end()) {
        return;
    }
    const int pos = static_cast<int>(std::distance(m_shuffleOrder.begin(), it));
    if (pos > m_shuffleCursor) {
        ++m_shuffleCursor;
        std::swap(m_shuffleOrder[static_cast<size_t>(m_shuffleCursor)],
                  m_shuffleOrder[static_cast<size_t>(pos)]);
    }
}

void QueueTraversalPolicy::onItemRemoved(int removedIndex, int newCurrentIndex) {
    Q_UNUSED(newCurrentIndex);
    if (removedIndex < 0 || removedIndex >= m_queueSize) {
        return;
    }
    --m_queueSize;
    if (m_queueSize <= 0) {
        m_queueSize = 0;
        m_shuffleOrder.clear();
        m_shuffleCursor = -1;
        m_lastPlayedIndex = -1;
        return;
    }

    if (m_lastPlayedIndex == removedIndex) {
        m_lastPlayedIndex = -1;
    } else if (m_lastPlayedIndex > removedIndex) {
        --m_lastPlayedIndex;
    }

    if (!m_shuffleOrder.empty()) {
        auto it = std::find(m_shuffleOrder.begin(), m_shuffleOrder.end(), removedIndex);
        if (it != m_shuffleOrder.end()) {
            const int pos = static_cast<int>(std::distance(m_shuffleOrder.begin(), it));
            m_shuffleOrder.erase(it);
            if (pos <= m_shuffleCursor) {
                --m_shuffleCursor;
            }
        }
        for (int &entry : m_shuffleOrder) {
            if (entry > removedIndex) {
                --entry;
            }
        }
    }
}

void QueueTraversalPolicy::onItemMoved(int fromIndex, int toIndex) {
    if (fromIndex < 0 || fromIndex >= m_queueSize || toIndex < 0 || toIndex >= m_queueSize
        || fromIndex == toIndex) {
        return;
    }
    m_lastPlayedIndex = remapMovedIndex(m_lastPlayedIndex, fromIndex, toIndex);
    for (int &entry : m_shuffleOrder) {
        entry = remapMovedIndex(entry, fromIndex, toIndex);
    }
}

void QueueTraversalPolicy::onPlaybackFailed(int failedIndex) {
    onCurrentIndexSelected(failedIndex);
}

bool QueueTraversalPolicy::hasNext(int currentIndex) const {
    if (m_mode == QLatin1String("shuffle")) {
        return m_queueSize > 1;
    }
    return currentIndex >= 0 && currentIndex + 1 < m_queueSize;
}

int QueueTraversalPolicy::peekNext(int currentIndex) const {
    if (m_mode == QLatin1String("shuffle")) {
        if (m_queueSize <= 1 || m_shuffleOrder.empty()) {
            return -1;
        }
        const int nextPos = m_shuffleCursor + 1;
        if (nextPos >= 0 && nextPos < static_cast<int>(m_shuffleOrder.size())) {
            return m_shuffleOrder[static_cast<size_t>(nextPos)];
        }
        return -1;
    }
    if (currentIndex >= 0 && currentIndex + 1 < m_queueSize) {
        return currentIndex + 1;
    }
    return -1;
}

int QueueTraversalPolicy::advanceShuffle(const std::function<bool(int)> &tryPlay) {
    if (m_queueSize <= 1) {
        return -1;
    }

    if (static_cast<int>(m_shuffleOrder.size()) != m_queueSize) {
        const bool hasLast = (m_lastPlayedIndex >= 0 && m_lastPlayedIndex < m_queueSize);
        rebuildShuffleBag(m_lastPlayedIndex, hasLast, -1);
    }

    const int originIndex = (m_lastPlayedIndex >= 0 && m_lastPlayedIndex < m_queueSize)
                                ? m_lastPlayedIndex
                                : -1;
    std::vector<bool> tried(static_cast<size_t>(m_queueSize), false);
    int eligibleRemaining = m_queueSize;
    if (originIndex >= 0) {
        tried[static_cast<size_t>(originIndex)] = true;
        --eligibleRemaining;
    }

    int safetySteps = 0;
    const int maxSteps = m_queueSize * 2 + 2;
    while (eligibleRemaining > 0 && safetySteps < maxSteps) {
        ++safetySteps;
        if (m_shuffleCursor + 1 >= static_cast<int>(m_shuffleOrder.size())) {
            const int avoid = (m_lastPlayedIndex >= 0 && m_lastPlayedIndex < m_queueSize)
                                  ? m_lastPlayedIndex
                                  : originIndex;
            rebuildShuffleBag(-1, false, avoid);
        }
        if (m_shuffleOrder.empty()) {
            return -1;
        }

        ++m_shuffleCursor;
        const int candidate = m_shuffleOrder[static_cast<size_t>(m_shuffleCursor)];
        if (candidate < 0 || candidate >= m_queueSize) {
            continue;
        }
        if (tried[static_cast<size_t>(candidate)]) {
            continue;
        }
        tried[static_cast<size_t>(candidate)] = true;
        --eligibleRemaining;

        if (!tryPlay || tryPlay(candidate)) {
            m_lastPlayedIndex = candidate;
            return candidate;
        }
    }

    return -1;
}

int QueueTraversalPolicy::advanceSequential(int currentIndex,
                                            bool wrapAll,
                                            const std::function<bool(int)> &tryPlay) {
    if (m_queueSize <= 0) {
        return -1;
    }

    if (wrapAll) {
        const int start = (currentIndex >= 0 && currentIndex < m_queueSize)
                              ? (currentIndex + 1) % m_queueSize
                              : 0;
        for (int offset = 0; offset < m_queueSize; ++offset) {
            const int candidate = (start + offset) % m_queueSize;
            if (!tryPlay || tryPlay(candidate)) {
                m_lastPlayedIndex = candidate;
                return candidate;
            }
        }
        return -1;
    }

    if (currentIndex < 0) {
        return -1;
    }
    for (int candidate = currentIndex + 1; candidate < m_queueSize; ++candidate) {
        if (!tryPlay || tryPlay(candidate)) {
            m_lastPlayedIndex = candidate;
            return candidate;
        }
    }
    return -1;
}

int QueueTraversalPolicy::advanceForEof(int currentIndex, const std::function<bool(int)> &tryPlay) {
    if (m_mode == QLatin1String("shuffle")) {
        return advanceShuffle(tryPlay);
    }
    if (m_mode == QLatin1String("all")) {
        return advanceSequential(currentIndex, true, tryPlay);
    }
    return advanceSequential(currentIndex, false, tryPlay);
}

int QueueTraversalPolicy::advanceManualNext(int currentIndex, const std::function<bool(int)> &tryPlay) {
    if (m_mode == QLatin1String("shuffle")) {
        return advanceShuffle(tryPlay);
    }
    return advanceSequential(currentIndex, false, tryPlay);
}

} // namespace luma
