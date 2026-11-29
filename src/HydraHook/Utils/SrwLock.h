/**
 * @file SrwLock.h
 * @brief RAII guards for Win32 SRWLOCK.
 *
 * Operates on caller-owned SRWLOCK values (typically SRWLOCK_INIT statics) so
 * there is no dynamic construction and no DLL_PROCESS_DETACH destructor work.
 *
 * @internal
 */

#pragma once

#include <Windows.h>

/** @brief Shared (reader) lock. Call unlock() to release before COM Release or similar. */
class SrwSharedLock
{
public:
	explicit SrwSharedLock(PSRWLOCK lock) noexcept : lock_(lock)
	{
		AcquireSRWLockShared(lock_);
	}

	~SrwSharedLock() { unlock(); }

	void unlock() noexcept
	{
		if (!lock_)
			return;
		ReleaseSRWLockShared(lock_);
		lock_ = nullptr;
	}

	SrwSharedLock(const SrwSharedLock&) = delete;
	SrwSharedLock& operator=(const SrwSharedLock&) = delete;
	SrwSharedLock(SrwSharedLock&&) = delete;
	SrwSharedLock& operator=(SrwSharedLock&&) = delete;

private:
	PSRWLOCK lock_;
};

/** @brief Exclusive (writer) lock. Call unlock() to release before COM Release or similar. */
class SrwExclusiveLock
{
public:
	explicit SrwExclusiveLock(PSRWLOCK lock) noexcept : lock_(lock)
	{
		AcquireSRWLockExclusive(lock_);
	}

	~SrwExclusiveLock() { unlock(); }

	void unlock() noexcept
	{
		if (!lock_)
			return;
		ReleaseSRWLockExclusive(lock_);
		lock_ = nullptr;
	}

	SrwExclusiveLock(const SrwExclusiveLock&) = delete;
	SrwExclusiveLock& operator=(const SrwExclusiveLock&) = delete;
	SrwExclusiveLock(SrwExclusiveLock&&) = delete;
	SrwExclusiveLock& operator=(SrwExclusiveLock&&) = delete;

private:
	PSRWLOCK lock_;
};

/** @brief Non-blocking exclusive lock. True when the lock was acquired. */
class SrwTryExclusiveLock
{
public:
	explicit SrwTryExclusiveLock(PSRWLOCK lock) noexcept
		: lock_(lock)
		, owned_(TryAcquireSRWLockExclusive(lock_) != FALSE)
	{
	}

	~SrwTryExclusiveLock() { unlock(); }

	void unlock() noexcept
	{
		if (!owned_)
			return;
		ReleaseSRWLockExclusive(lock_);
		owned_ = false;
	}

	explicit operator bool() const noexcept { return owned_; }
	bool owns_lock() const noexcept { return owned_; }

	SrwTryExclusiveLock(const SrwTryExclusiveLock&) = delete;
	SrwTryExclusiveLock& operator=(const SrwTryExclusiveLock&) = delete;
	SrwTryExclusiveLock(SrwTryExclusiveLock&&) = delete;
	SrwTryExclusiveLock& operator=(SrwTryExclusiveLock&&) = delete;

private:
	PSRWLOCK lock_;
	bool owned_;
};

/** @brief Non-blocking shared lock. True when the lock was acquired. */
class SrwTrySharedLock
{
public:
	explicit SrwTrySharedLock(PSRWLOCK lock) noexcept
		: lock_(lock)
		, owned_(TryAcquireSRWLockShared(lock_) != FALSE)
	{
	}

	~SrwTrySharedLock() { unlock(); }

	void unlock() noexcept
	{
		if (!owned_)
			return;
		ReleaseSRWLockShared(lock_);
		owned_ = false;
	}

	explicit operator bool() const noexcept { return owned_; }
	bool owns_lock() const noexcept { return owned_; }

	SrwTrySharedLock(const SrwTrySharedLock&) = delete;
	SrwTrySharedLock& operator=(const SrwTrySharedLock&) = delete;
	SrwTrySharedLock(SrwTrySharedLock&&) = delete;
	SrwTrySharedLock& operator=(SrwTrySharedLock&&) = delete;

private:
	PSRWLOCK lock_;
	bool owned_;
};
