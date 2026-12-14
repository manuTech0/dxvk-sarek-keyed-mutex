#include "../d3d11/d3d11_keyed_mutex.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

namespace dxvk {
  Logger Logger::s_instance("keyed_mutex_test.log");
}

using namespace dxvk;

namespace {

  int g_failures = 0;

  #define CHECK(cond) do { \
    if (!(cond)) { \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      g_failures++; \
    } \
  } while (0)

  #define CHECK_HR(expr, expected) CHECK(HRESULT(expr) == HRESULT(expected))

  Com<D3D11KeyedMutex> Create(HANDLE h, std::atomic<uint32_t>* drains = nullptr) {
    D3D11KeyedMutex::DrainCallback drain;

    if (drains != nullptr)
      drain = [drains] { drains->fetch_add(1); };

    return new D3D11KeyedMutex(nullptr, h, std::move(drain));
  }


  void TestInitialKeyAndOwnership() {
    Com<D3D11KeyedMutex> a = Create(HANDLE(0x1000));
    Com<D3D11KeyedMutex> b = Create(HANDLE(0x1000));

    // The initial key is 0 and the mutex is free.
    CHECK_HR(a->AcquireSync(0, 0), S_OK);

    // Not re-entrant on the same instance.
    CHECK_HR(a->AcquireSync(0, 0), DXGI_ERROR_INVALID_CALL);

    // Another instance may not acquire while it is held.
    CHECK_HR(b->AcquireSync(0, 0), WAIT_TIMEOUT);

    // Releasing publishes the next key.
    CHECK_HR(a->ReleaseSync(1), S_OK);

    // The released instance may not release again.
    CHECK_HR(a->ReleaseSync(2), E_FAIL);

    // The waiter for the published key succeeds.
    CHECK_HR(b->AcquireSync(1, 0), S_OK);
    CHECK_HR(b->ReleaseSync(0), S_OK);
  }


  void TestTimeout() {
    Com<D3D11KeyedMutex> a = Create(HANDLE(0x2000));
    Com<D3D11KeyedMutex> b = Create(HANDLE(0x2000));

    CHECK_HR(a->AcquireSync(0, 0), S_OK);

    auto start = std::chrono::steady_clock::now();
    CHECK_HR(b->AcquireSync(1, 60), WAIT_TIMEOUT);
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start).count();

    CHECK(elapsed >= 50);
    CHECK(elapsed < 1000);

    CHECK_HR(a->ReleaseSync(1), S_OK);
  }


  void TestBlockingHandoff() {
    Com<D3D11KeyedMutex> a = Create(HANDLE(0x3000));
    Com<D3D11KeyedMutex> b = Create(HANDLE(0x3000));

    CHECK_HR(a->AcquireSync(0, INFINITE), S_OK);

    std::thread t([&a] {
      Sleep(50);
      a->ReleaseSync(1);
    });

    CHECK_HR(b->AcquireSync(1, INFINITE), S_OK);
    t.join();

    CHECK_HR(b->ReleaseSync(0), S_OK);
  }


  void TestDrain() {
    std::atomic<uint32_t> drains = { 0 };

    Com<D3D11KeyedMutex> a = Create(HANDLE(0x4000), &drains);
    CHECK_HR(a->AcquireSync(0, 0), S_OK);
    CHECK(drains.load() == 0);

    CHECK_HR(a->ReleaseSync(1), S_OK);
    CHECK(drains.load() == 1);

    // An illegal release must not drain.
    CHECK_HR(a->ReleaseSync(2), E_FAIL);
    CHECK(drains.load() == 1);
  }


  void TestMutualExclusion() {
    const int threadCount = 4;
    const int iterations = 200;

    std::atomic<int> holders = { 0 };
    std::atomic<int> overlaps = { 0 };
    std::vector<std::thread> threads;

    for (int i = 0; i < threadCount; i++) {
      threads.emplace_back([&] {
        Com<D3D11KeyedMutex> m = Create(HANDLE(0x5000));

        for (int j = 0; j < iterations; j++) {
          if (m->AcquireSync(0, INFINITE) != S_OK) {
            overlaps++;
            continue;
          }

          if (holders.fetch_add(1) != 0)
            overlaps++;

          std::this_thread::yield();

          holders.fetch_sub(1);
          m->ReleaseSync(0);
        }
      });
    }

    for (auto& t : threads)
      t.join();

    CHECK(overlaps.load() == 0);
  }


  void TestLostWakeups() {
    Com<D3D11KeyedMutex> starter = Create(HANDLE(0x7000));
    CHECK_HR(starter->AcquireSync(0, 0), S_OK);
    CHECK_HR(starter->ReleaseSync(1), S_OK);

    const int threadCount = 4;
    std::atomic<int> successes = { 0 };
    std::vector<std::thread> threads;

    for (int i = 0; i < threadCount; i++) {
      threads.emplace_back([&] {
        Com<D3D11KeyedMutex> m = Create(HANDLE(0x7000));

        if (m->AcquireSync(1, 10000) == S_OK) {
          successes++;
          Sleep(5);
          m->ReleaseSync(1);
        }
      });
    }

    for (auto& t : threads)
      t.join();

    CHECK(successes.load() == threadCount);
  }


  void TestHandleReuse() {
    {
      Com<D3D11KeyedMutex> a = Create(HANDLE(0x8000));
      CHECK_HR(a->AcquireSync(0, 0), S_OK);
      CHECK_HR(a->ReleaseSync(42), S_OK);
    }

    // No instance is left, so a new resource that reuses the handle value
    // must start from the initial key again.
    Com<D3D11KeyedMutex> b = Create(HANDLE(0x8000));
    CHECK_HR(b->AcquireSync(0, 0), S_OK);
    CHECK_HR(b->ReleaseSync(1), S_OK);
  }


  void TestDestroyWhileOwned() {
    Com<D3D11KeyedMutex> a = Create(HANDLE(0x9000));
    CHECK_HR(a->AcquireSync(0, 0), S_OK);

    // Destroying the owner abandons the mutex instead of leaving it held.
    a = nullptr;

    Com<D3D11KeyedMutex> b = Create(HANDLE(0x9000));
    CHECK_HR(b->AcquireSync(0, 0), WAIT_ABANDONED);
    CHECK_HR(b->ReleaseSync(1), S_OK);
  }


  void TestSameInstanceThreads() {
    Com<D3D11KeyedMutex> m = Create(HANDLE(0xB000));
    CHECK_HR(m->AcquireSync(0, 0), S_OK);

    HRESULT hr = E_FAIL;
    std::thread t([&] { hr = m->AcquireSync(0, 100); });
    t.join();

    CHECK_HR(hr, DXGI_ERROR_INVALID_CALL);
    CHECK_HR(m->ReleaseSync(1), S_OK);
  }


  void TestConcurrentStateLifetime() {
    std::vector<std::thread> threads;

    for (int i = 0; i < 4; i++) {
      threads.emplace_back([&] {
        for (int j = 0; j < 100; j++) {
          Com<D3D11KeyedMutex> m = Create(HANDLE(0xA000));

          if (m->AcquireSync(0, 10) == S_OK)
            m->ReleaseSync(0);
        }
      });
    }

    for (auto& t : threads)
      t.join();
  }


  // Tests based on the documented Microsoft IDXGIKeyedMutex semantics:
  // https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgikeyedmutex-acquiresync
  // https://learn.microsoft.com/en-us/windows/win32/api/dxgi/nf-dxgi-idxgikeyedmutex-releasesync

  void TestMsKeySemantics() {
    // "On initial creation, the surface is unowned and any device can call
    // AcquireSync. For an unowned device, only a key of 0 will succeed.
    // Calling AcquireSync for any other key will stall the calling CPU thread."
    Com<D3D11KeyedMutex> a = Create(HANDLE(0xC000));
    CHECK_HR(a->AcquireSync(1, 0), WAIT_TIMEOUT);
    CHECK_HR(a->AcquireSync(0, 0), S_OK);

    // "A keyed mutex does not support recursive calls to AcquireSync."
    CHECK(FAILED(a->AcquireSync(0, 0)));

    // "If the surface is owned by a device when you call AcquireSync, the
    // CPU thread ... will stall until the owning device calls ReleaseSync
    // using the same Key."
    Com<D3D11KeyedMutex> b = Create(HANDLE(0xC000));
    auto start = std::chrono::steady_clock::now();
    CHECK_HR(b->AcquireSync(0, 50), WAIT_TIMEOUT);
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::steady_clock::now() - start).count();
    CHECK(elapsed >= 40);

    // "If the surface is unowned when you call AcquireSync ... it will
    // succeed if you specify the same key that was specified when the
    // ReleaseSync method was last called. Calling AcquireSync using any
    // other key will cause a stall."
    CHECK_HR(a->ReleaseSync(5), S_OK);
    CHECK_HR(b->AcquireSync(4, 0), WAIT_TIMEOUT);
    CHECK_HR(b->AcquireSync(5, 0), S_OK);
    CHECK_HR(b->ReleaseSync(0), S_OK);
  }


  void TestMsTimeoutConstants() {
    // "AcquireSync can also return the following DWORD constants.
    // Therefore, you should explicitly check for these constants. If you
    // only use the SUCCEEDED macro ... you will not catch these constants."
    Com<D3D11KeyedMutex> a = Create(HANDLE(0xD000));
    CHECK_HR(a->AcquireSync(0, 0), S_OK);

    Com<D3D11KeyedMutex> b = Create(HANDLE(0xD000));
    HRESULT hr = b->AcquireSync(1, 0);

    CHECK(hr == HRESULT(WAIT_TIMEOUT));
    CHECK(SUCCEEDED(hr));
    CHECK(hr != DXGI_ERROR_WAIT_TIMEOUT);

    CHECK_HR(a->ReleaseSync(1), S_OK);
  }


  void TestMsReleaseWithoutOwnership() {
    // "If the device attempted to release a keyed mutex that is not valid
    // or owned by the device, ReleaseSync returns E_FAIL."
    Com<D3D11KeyedMutex> a = Create(HANDLE(0xE000));
    CHECK_HR(a->ReleaseSync(1), E_FAIL);
  }


  void TestMsMultipleWaitersSameKey() {
    // "When the owning device calls ReleaseSync with a particular key, and
    // more than one device is waiting after calling AcquireSync using the
    // same key, any one of the waiting devices could be woken up first.
    // The order in which devices are woken up is undefined."
    Com<D3D11KeyedMutex> owner = Create(HANDLE(0xF000));
    CHECK_HR(owner->AcquireSync(0, 0), S_OK);

    const int threadCount = 2;
    std::atomic<int> acquired = { 0 };
    std::vector<std::thread> threads;

    for (int i = 0; i < threadCount; i++) {
      threads.emplace_back([&] {
        Com<D3D11KeyedMutex> m = Create(HANDLE(0xF000));

        if (m->AcquireSync(1, 5000) == S_OK) {
          acquired++;
          Sleep(20);
          m->ReleaseSync(1);
        }
      });
    }

    Sleep(50);
    CHECK(acquired.load() == 0);

    CHECK_HR(owner->ReleaseSync(1), S_OK);

    for (auto& t : threads)
      t.join();

    CHECK(acquired.load() == threadCount);
  }


  void TestMsAbandoned() {
    // "WAIT_ABANDONED - The shared surface and keyed mutex are no longer
    // in a consistent state. If AcquireSync returns this value, you
    // should release and recreate both the keyed mutex and the shared
    // surface."
    Com<D3D11KeyedMutex> owner = Create(HANDLE(0x11000));
    CHECK_HR(owner->AcquireSync(0, 0), S_OK);
    owner = nullptr;

    Com<D3D11KeyedMutex> next = Create(HANDLE(0x11000));
    CHECK_HR(next->AcquireSync(0, 0), WAIT_ABANDONED);
    CHECK_HR(next->ReleaseSync(1), S_OK);
  }

}

int main() {
  TestInitialKeyAndOwnership();
  TestTimeout();
  TestBlockingHandoff();
  TestDrain();
  TestMutualExclusion();
  TestLostWakeups();
  TestHandleReuse();
  TestDestroyWhileOwned();
  TestSameInstanceThreads();
  TestConcurrentStateLifetime();
  TestMsKeySemantics();
  TestMsTimeoutConstants();
  TestMsReleaseWithoutOwnership();
  TestMsMultipleWaitersSameKey();
  TestMsAbandoned();

  std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "PASSED", g_failures);
  return g_failures ? 1 : 0;
}
