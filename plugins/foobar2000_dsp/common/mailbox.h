/* ========================================
 *  mailbox.h - settings from the main thread to the audio thread, no lock
 *
 *  Shared by the foobar2000 components. apply_preset() runs on the main
 *  thread and on_chunk() on the playback thread; a mutex between them is a
 *  lock on the playback side, and one held by a lower-priority thread is a
 *  dropout. A triple buffer needs none. No SDK in here.
 * ======================================== */

#ifndef FOO_DSP_COMMON_MAILBOX_H
#define FOO_DSP_COMMON_MAILBOX_H

#include <atomic>

namespace rt {

//! The newest value one thread posts for another to pick up: a triple buffer,
//! so neither side takes a lock or waits, and the reader never sees a value
//! half written. One writer at a time and one reader; a caller with several
//! writers serialises them on its own side. For a DSP's settings, which
//! apply_preset posts from the main thread and on_chunk takes.
template <typename T>
class Mailbox {
public:
    explicit Mailbox(const T & v = T()) : m_middle(1u), m_back(2u), m_front(0u) {
        m_slot[0] = m_slot[1] = m_slot[2] = v;
    }

    //! The writer's side: `v` becomes the newest.
    void post(const T & v) {
        m_slot[m_back] = v;
        m_back = m_middle.exchange(m_back | kFresh, std::memory_order_acq_rel) & kIndex;
    }

    //! The reader's side: the newest value in `out`, and true if it arrived
    //! since the last take().
    bool take(T & out) {
        bool fresh = false;
        if (m_middle.load(std::memory_order_relaxed) & kFresh) {
            m_front = m_middle.exchange(m_front, std::memory_order_acq_rel) & kIndex;
            fresh = true;
        }
        out = m_slot[m_front];
        return fresh;
    }

private:
    enum : unsigned { kIndex = 3u, kFresh = 4u };
    T                     m_slot[3];
    std::atomic<unsigned> m_middle;   //!< the slot between, and whether it is newer than the front
    unsigned              m_back;     //!< the writer's
    unsigned              m_front;    //!< the reader's
};

} // namespace rt

#endif // FOO_DSP_COMMON_MAILBOX_H
