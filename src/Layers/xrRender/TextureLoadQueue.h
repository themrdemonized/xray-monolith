#pragma once

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>

// Priorities of a waiting texture load, highest first
enum texture_load_priority
{
	tlp_now = 0,	// needed for the current view
	tlp_soon,		// used by a draw, or created during play
	tlp_background,	// prefetch
	tlp_count,
	tlp_none = tlp_count
};

// Embedded in the queued object. prev, next and priority are written under the queue
// lock; priority is atomic so it can be checked without it.
struct texture_queue_entry
{
	texture_queue_entry* prev = nullptr;
	texture_queue_entry* next = nullptr;
	std::atomic<int> priority{tlp_none};
	// Runners that took this entry and still use it. Its owner must not be destroyed
	// before this is zero, see wait_taken().
	std::atomic<int> taken{0};

	bool waiting() const { return priority.load(std::memory_order_acquire) != tlp_none; }
};

// Orders waiting loads and limits how many run at once. It starts no tasks itself:
// push() tells the caller when one more runner is needed, and the caller submits a task
// that calls run(). A runner takes entries until none are left.
//
// The queue does not own entries. An owner that goes away calls drop() and then
// wait_taken(), after which no runner can reach it.
class texture_load_queue_core
{
	// Every n-th take prefers the background list, so it advances under constant demand
	static constexpr unsigned background_share = 8;

	struct list
	{
		texture_queue_entry* head = nullptr;
		texture_queue_entry* tail = nullptr;
		unsigned size = 0;
	};

	mutable std::mutex m_lock;
	std::condition_variable m_idle;
	list m_lists[tlp_count];
	unsigned m_limit = 0;	// 0: no limit
	unsigned m_runners = 0;	// submitted and not finished
	unsigned m_active = 0;	// entries taken and not finished
	unsigned m_takes = 0;

	void link(texture_queue_entry& e, int priority)
	{
		list& l = m_lists[priority];
		e.prev = l.tail;
		e.next = nullptr;
		(l.tail ? l.tail->next : l.head) = &e;
		l.tail = &e;
		++l.size;
		e.priority.store(priority, std::memory_order_release);
	}

	void unlink(texture_queue_entry& e)
	{
		list& l = m_lists[e.priority.load(std::memory_order_relaxed)];
		(e.prev ? e.prev->next : l.head) = e.next;
		(e.next ? e.next->prev : l.tail) = e.prev;
		--l.size;
		e.prev = e.next = nullptr;
		e.priority.store(tlp_none, std::memory_order_release);
	}

	texture_queue_entry* first()
	{
		if (++m_takes % background_share == 0 && m_lists[tlp_background].head)
			return m_lists[tlp_background].head;
		for (list& l : m_lists)
			if (l.head)
				return l.head;
		return nullptr;
	}

	bool raise_waiting(texture_queue_entry& e, int priority)
	{
		const int was = e.priority.load(std::memory_order_relaxed);
		if (was == tlp_none || priority >= was)
			return false;
		unlink(e);
		link(e, priority); // raise
		return true;
	}

	static int clamp(int priority)
	{
		return priority < 0 || priority >= tlp_count ? int(tlp_background) : priority;
	}

public:
	// Applies to the next push and to runners as they finish an entry
	void set_limit(unsigned limit)
	{
		std::lock_guard<std::mutex> guard(m_lock);
		m_limit = limit;
	}

	// Adds an entry. True if the caller must submit one runner. An entry that still waits
	// from an earlier push is kept, at the higher of the two priorities.
	bool push(texture_queue_entry& e, int priority)
	{
		std::lock_guard<std::mutex> guard(m_lock);
		if (e.waiting())
		{
			raise_waiting(e, clamp(priority));
			return false;
		}
		link(e, clamp(priority));
		if (m_limit && m_runners >= m_limit)
			return false;
		++m_runners;
		return true;
	}

	// Moves a waiting entry up. False if it is not waiting or already as high.
	bool raise(texture_queue_entry& e, int priority)
	{
		std::lock_guard<std::mutex> guard(m_lock);
		return raise_waiting(e, clamp(priority));
	}

	// Removes a waiting entry. False if it was not waiting.
	bool drop(texture_queue_entry& e)
	{
		std::lock_guard<std::mutex> guard(m_lock);
		if (!e.waiting())
			return false;
		unlink(e);
		return true;
	}

	static void wait_taken(const texture_queue_entry& e)
	{
		while (e.taken.load(std::memory_order_acquire) != 0)
			std::this_thread::yield();
	}

	// One runner. work(entry) is called without the lock.
	template <typename Work>
	void run(Work&& work)
	{
		std::unique_lock<std::mutex> guard(m_lock);
		while (!m_limit || m_runners <= m_limit)
		{
			texture_queue_entry* e = first();
			if (!e)
				break;
			unlink(*e);
			e->taken.fetch_add(1, std::memory_order_relaxed);
			++m_active;
			guard.unlock();
			work(*e);
			// The owner may free the entry from here on
			e->taken.fetch_sub(1, std::memory_order_release);
			guard.lock();
			if (--m_active == 0)
				m_idle.notify_all();
		}
		--m_runners;
	}

	// Removes everything that waits, calling cancelled(entry) for each under the lock,
	// then returns once no entry is being worked on. Not from inside work().
	template <typename Cancelled>
	void drain(Cancelled&& cancelled)
	{
		std::unique_lock<std::mutex> guard(m_lock);
		for (list& l : m_lists)
			while (texture_queue_entry* e = l.head)
			{
				unlink(*e);
				cancelled(*e);
			}
		m_idle.wait(guard, [this] { return m_active == 0; });
	}

	unsigned waiting(int priority) const
	{
		std::lock_guard<std::mutex> guard(m_lock);
		return m_lists[clamp(priority)].size;
	}

	bool idle() const
	{
		std::lock_guard<std::mutex> guard(m_lock);
		for (const list& l : m_lists)
			if (l.head)
				return false;
		return m_active == 0 && m_runners == 0;
	}
};
