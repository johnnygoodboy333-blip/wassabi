#pragma once
#include <Windows.h>

class OrionOnce
{
    SRWLOCK lock_ = SRWLOCK_INIT;
    bool done_ = false;

  public:
    template <class F> bool CallOnce(F&& fn) noexcept
    {
        AcquireSRWLockExclusive(&lock_);
        bool ok = done_;
        if (!done_)
        {
            try
            {
                fn();
                done_ = true;
            }
            catch (...)
            {
                done_ = false;
            }
            ok = done_;
        }
        ReleaseSRWLockExclusive(&lock_);
        return ok;
    }

    bool Done() const noexcept
    {
        AcquireSRWLockShared(const_cast<SRWLOCK*>(&lock_));
        bool value = done_;
        ReleaseSRWLockShared(const_cast<SRWLOCK*>(&lock_));
        return value;
    }
};
