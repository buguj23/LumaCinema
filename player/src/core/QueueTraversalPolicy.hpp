#pragma once

#include <QString>

#include <functional>
#include <vector>

namespace luma {

/**
 * First-class queue traversal policy supporting sequential ("off"),
 * loop-one ("one"), loop-all ("all"), and Fisher-Yates shuffle bag ("shuffle").
 *
 * Guarantees for "shuffle" mode:
 * - First-class traversal (mid-queue EOF advances via shuffle bag, never falls back to linear A -> B).
 * - Full-queue coverage: every item in [0, queueSize - 1] is visited once per cycle before repeating.
 * - Non-immediate repeat across cycle boundaries when queueSize > 1.
 * - Clean handling of queue rebuilds, item deletions, item moves, mode toggles, and playback failures.
 */
class QueueTraversalPolicy {
public:
    /// Returns a random integer in [0, bound - 1] for bound > 0.
    using BoundedRng = std::function<int(int bound)>;

    explicit QueueTraversalPolicy(BoundedRng rng = {});

    void setRng(BoundedRng rng);

    QString mode() const { return m_mode; }
    int queueSize() const { return m_queueSize; }
    int lastPlayedIndex() const { return m_lastPlayedIndex; }

    /// Normalizes unknown mode strings to "off".
    static QString normalizeMode(const QString &mode);

    /// Updates loop/shuffle mode and initializes or clears the shuffle bag accordingly.
    void setMode(const QString &mode, int currentIndex);

    /// Resets state for a new/replaced queue of size `newSize` starting at `currentIndex`.
    void onQueueReset(int newSize, int currentIndex);

    /// Notifies the policy that `currentIndex` was explicitly selected (e.g. manual jump or pre-queue commit).
    void onCurrentIndexSelected(int currentIndex);

    /// Updates internal indices after an item at `removedIndex` was removed from the queue.
    void onItemRemoved(int removedIndex, int newCurrentIndex);

    /// Updates internal indices after an item was moved from `fromIndex` to `toIndex`.
    void onItemMoved(int fromIndex, int toIndex);

    /// Marks `failedIndex` as failed/visited so subsequent traversal skips past it cleanly.
    void onPlaybackFailed(int failedIndex);

    /// True if a next queue item is available from `currentIndex` under the active mode.
    bool hasNext(int currentIndex) const;

    /// Returns the next queue index without mutating RNG or advancing the cursor, or -1 if unavailable/unrolled.
    int peekNext(int currentIndex) const;

    /// Advances on EOF under the active traversal policy ("off", "one", "all", "shuffle").
    /// Calls `tryPlay(candidateIndex)` until one succeeds or all eligible candidates are exhausted.
    /// Returns the played index on success, or -1 if no playable next item exists.
    int advanceForEof(int currentIndex, const std::function<bool(int)> &tryPlay);

    /// Advances on manual "Next" action. In "shuffle" mode uses shuffle traversal;
    /// in other modes preserves sequential advancement.
    int advanceManualNext(int currentIndex, const std::function<bool(int)> &tryPlay);

private:
    int nextBounded(int bound);
    void rebuildShuffleBag(int currentIndex, bool placeCurrentFirst, int avoidFirstIndex);
    int advanceShuffle(const std::function<bool(int)> &tryPlay);
    int advanceSequential(int currentIndex, bool wrapAll, const std::function<bool(int)> &tryPlay);

    BoundedRng m_rng;
    QString m_mode = QStringLiteral("off");
    int m_queueSize = 0;
    std::vector<int> m_shuffleOrder;
    int m_shuffleCursor = -1;
    int m_lastPlayedIndex = -1;
};

} // namespace luma
