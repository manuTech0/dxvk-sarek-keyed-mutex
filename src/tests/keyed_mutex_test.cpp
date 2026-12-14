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

    return new D3D11KeyedMutex(h, std::move(drain));
  }


  void TestInitialKeyAndOwnership() {
    Com<D3D11KeyedMutex> a = Create(HANDLE(0x1000));
    Com<D3D11KeyedMutex> b = Create(HANDLE(0x1000));

    // The initial key is 0 and the mutex is free.
    CHECK_HR(a->AcquireSync(0, 0), S_OK);

    // Not re-entrant on the same instance.
    CHECK_HR(a->AcquireSync(0, 0), DXGI_ERROR_INVALID_CALL);

    // Another instance may not acquire while it is held.
    CHECK_HR(b->AcquireSync(0, 0), DXGI_ERROR_WAIT_TIMEOUT);

    // Releasing publishes the next key.
    CHECK_HR(a->ReleaseSync(1), S_OK);

    // The released instance may not release again.
    CHECK_HR(a->ReleaseSync(2), DXGI_ERROR_INVALID_CALL);

    // The waiter for the published key succeeds.
    CHECK_HR(b->AcquireSync(1, 0), S_OK);
    CHECK_HR(b->ReleaseSync(0), S_OK);
  }


  void TestTimeout() {
    Com<D3D11KeyedMutex> a = Create(HANDLE(0x2000));
    Com<D3D11KeyedMutex> b = Create(HANDLE(0x2000));

    CHECK_HR(a->AcquireSync(0, 0), S_OK);

    auto start = std::chrono::steady_clock::now();
    CHECK_HR(b->AcquireSync(1, 60), DXGI_ERROR_WAIT_TIMEOUT);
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
    CHECK_HR(a->ReleaseSync(2), DXGI_ERROR_INVALID_CALL);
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

    // Destroying the owner must not leave the mutex permanently held.
    a = nullptr;

    Com<D3D11KeyedMutex> b = Create(HANDLE(0x9000));
    CHECK_HR(b->AcquireSync(0, 0), S_OK);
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

  std::printf("%s (%d failures)\n", g_failures ? "FAILED" : "PASSED", g_failures);
  return g_failures ? 1 : 0;
}
