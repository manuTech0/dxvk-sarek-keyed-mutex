#include "d3d11_keyed_mutex.h"

#include "../util/log/log.h"

#include <cstdlib>
#include <mutex>
#include <unordered_map>

namespace dxvk {

  struct D3D11KeyedMutexState {
    SRWLOCK           lock = { };
    CONDITION_VARIABLE cond = { };
    UINT64            key = 0;
    UINT64            id = 0;
    UINT64            ownerId = 0;
    bool              held = false;
    bool              releasing = false;
    bool              abandoned = false;
  };

  namespace {

    // The state is shared by every texture that refers to the same
    // shared handle. It is held weakly by the map so that it goes
    // away together with the last texture using it, which keeps a
    // recycled handle from inheriting a stale key.
    std::mutex s_stateMutex;
    std::unordered_map<UINT64, std::weak_ptr<D3D11KeyedMutexState>> s_states;

    // Abandoned states are kept alive until the next acquirer consumes the
    // abandonment, like the kernel mutex object on Windows which outlives
    // the interface that abandoned it.
    std::unordered_map<UINT64, std::shared_ptr<D3D11KeyedMutexState>> s_abandoned;

    std::atomic<UINT64> s_instanceCounter = { 0u };
    std::atomic<UINT64> s_destroyCount = { 0u };

    // Aggregate diagnostics
    std::atomic<uint64_t> s_acquireSuccess = { 0 };
    std::atomic<uint64_t> s_acquireTimeout = { 0 };
    std::atomic<uint64_t> s_acquireInvalid = { 0 };
    std::atomic<uint64_t> s_releaseSuccess = { 0 };
    std::atomic<uint64_t> s_releaseInvalid = { 0 };
    std::atomic<uint64_t> s_drainCount = { 0 };
    std::atomic<uint64_t> s_drainTotalMs = { 0 };
    std::atomic<uint64_t> s_drainMaxMs = { 0 };
    std::atomic<uint64_t> s_waitTotalMs = { 0 };
    std::atomic<uint64_t> s_waitMaxMs = { 0 };

    void Increment(std::atomic<uint64_t>& counter, uint64_t value = 1) {
      counter.fetch_add(value, std::memory_order_relaxed);
    }

    void UpdateMax(std::atomic<uint64_t>& counter, uint64_t value) {
      uint64_t current = counter.load(std::memory_order_relaxed);

      while (value > current
          && !counter.compare_exchange_weak(current, value, std::memory_order_relaxed)) {
        // Retry with the updated value
      }
    }

    bool TraceEnabled() {
      static const bool enabled = std::getenv("DXVK_KEYED_MUTEX_LOG") != nullptr;
      return enabled;
    }

    DWORD GetMaxWait() {
      static const DWORD maxWait = [] {
        const char* env = std::getenv("DXVK_KEYED_MUTEX_MAX_WAIT_MS");
        return env != nullptr ? DWORD(strtoul(env, nullptr, 0)) : 0u;
      }();
      return maxWait;
    }

    std::shared_ptr<D3D11KeyedMutexState> GetState(HANDLE sharedHandle, bool& created) {
      std::lock_guard<std::mutex> guard(s_stateMutex);

      UINT64 id = UINT64(uintptr_t(sharedHandle));

      auto entry = s_states.find(id);
      if (entry != s_states.end()) {
        if (auto state = entry->second.lock()) {
          created = false;
          return state;
        }

        s_states.erase(entry);
      }

      auto state = std::shared_ptr<D3D11KeyedMutexState>(
        new D3D11KeyedMutexState(), [id](D3D11KeyedMutexState* p) {
          {
            std::lock_guard<std::mutex> lock(s_stateMutex);
            auto it = s_states.find(id);
            if (it != s_states.end() && it->second.expired())
              s_states.erase(it);
          }
          delete p;
        });
      state->id = id;

      s_states.emplace(id, state);
      created = true;
      return state;
    }

    void TraceOp(
      const char*                 op,
            UINT64                id,
            UINT64                instance,
            UINT64                key,
            UINT64                current,
            bool                  held,
            UINT64                owner,
      const char*                 result,
            ULONGLONG             elapsed = 0) {
      if (!TraceEnabled())
        return;

      Logger::info(str::format(
        "D3D11KeyedMutex: ", op,
        " pid ", GetCurrentProcessId(),
        " tid ", GetCurrentThreadId(),
        " handle 0x", std::hex, id, std::dec,
        " instance ", instance,
        " key ", key,
        " current ", current,
        " held ", held ? 1 : 0,
        " owner ", owner,
        " elapsed ", elapsed,
        " -> ", result));
    }

    void TraceSummary() {
      if (!TraceEnabled())
        return;

      Logger::info(str::format(
        "D3D11KeyedMutex: Summary",
        " acquire ok ", s_acquireSuccess.load(std::memory_order_relaxed),
        " timeout ", s_acquireTimeout.load(std::memory_order_relaxed),
        " invalid ", s_acquireInvalid.load(std::memory_order_relaxed),
        " | release ok ", s_releaseSuccess.load(std::memory_order_relaxed),
        " invalid ", s_releaseInvalid.load(std::memory_order_relaxed),
        " | drain ", s_drainCount.load(std::memory_order_relaxed),
        " total ", s_drainTotalMs.load(std::memory_order_relaxed), "ms",
        " max ", s_drainMaxMs.load(std::memory_order_relaxed), "ms",
        " | wait total ", s_waitTotalMs.load(std::memory_order_relaxed), "ms",
        " max ", s_waitMaxMs.load(std::memory_order_relaxed), "ms"));
    }

  }

  D3D11KeyedMutex::D3D11KeyedMutex(
          ID3D11Device*           pDevice,
          HANDLE                  SharedHandle,
          DrainCallback&&         Drain)
  : m_device(pDevice),
    m_instanceId(++s_instanceCounter),
    m_drain(std::move(Drain)) {
    bool created = false;
    m_state = GetState(SharedHandle, created);

    TraceOp("Create", m_state->id, m_instanceId, 0,
      m_state->key, m_state->held, m_state->ownerId,
      created ? "OK (new state)" : "OK (shared state)");
  }


  D3D11KeyedMutex::~D3D11KeyedMutex() {
    // If the application destroys the last reference while the mutex is
    // still owned, abandon it like Windows does: the next acquirer gets
    // WAIT_ABANDONED and is expected to recreate the shared resource.
    bool owned = false;

    AcquireSRWLockExclusive(&m_state->lock);
    if (m_state->held && m_state->ownerId == m_instanceId) {
      m_state->held = false;
      m_state->ownerId = 0;
      m_state->releasing = false;
      m_state->abandoned = true;
      owned = true;
      WakeAllConditionVariable(&m_state->cond);
    }
    UINT64 currentKey = m_state->key;
    bool held = m_state->held;
    UINT64 ownerId = m_state->ownerId;
    ReleaseSRWLockExclusive(&m_state->lock);

    if (owned) {
      Logger::warn("D3D11KeyedMutex: Destroyed while owning the mutex, abandoned it.");

      std::lock_guard<std::mutex> guard(s_stateMutex);
      s_abandoned[m_state->id] = m_state;
    }

    TraceOp("Destroy", m_state->id, m_instanceId, 0,
      currentKey, held, ownerId, owned ? "OWNED" : "OK");

    if ((++s_destroyCount % 128) == 0)
      TraceSummary();
  }


  ULONG STDMETHODCALLTYPE D3D11KeyedMutex::AddRef() {
    return ++m_refCount;
  }


  ULONG STDMETHODCALLTYPE D3D11KeyedMutex::Release() {
    uint32_t refCount = --m_refCount;

    if (refCount == 0u)
      delete this;

    return refCount;
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::QueryInterface(
          REFIID                  riid,
          void**                  ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown)
     || riid == __uuidof(IDXGIKeyedMutex)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    return E_NOINTERFACE;
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::GetPrivateData(
          REFGUID                 Name,
          UINT*                   pDataSize,
          void*                   pData) {
    return m_privateData.getData(Name, pDataSize, pData);
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::SetPrivateData(
          REFGUID                 Name,
          UINT                    DataSize,
    const void*                   pData) {
    return m_privateData.setData(Name, DataSize, pData);
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::SetPrivateDataInterface(
          REFGUID                 Name,
    const IUnknown*               pUnknown) {
    return m_privateData.setInterface(Name, pUnknown);
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::GetParent(
          REFIID                  riid,
          void**                  ppParent) {
    return GetDevice(riid, ppParent);
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::GetDevice(
          REFIID                  riid,
          void**                  ppDevice) {
    if (ppDevice == nullptr)
      return E_POINTER;

    *ppDevice = nullptr;

    if (m_device == nullptr)
      return E_NOINTERFACE;

    return m_device->QueryInterface(riid, ppDevice);
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::AcquireSync(
          UINT64                  Key,
          DWORD                   dwMilliseconds) {
    D3D11KeyedMutexState* state = m_state.get();

    DWORD maxWait = GetMaxWait();
    DWORD timeout = dwMilliseconds;

    if (maxWait != 0 && (timeout == INFINITE || timeout > maxWait))
      timeout = maxWait;

    ULONGLONG start = GetTickCount64();
    bool warned = false;

    for (;;) {
      AcquireSRWLockExclusive(&state->lock);

      // An abandoned mutex is handed to the next acquirer regardless of
      // the key, with WAIT_ABANDONED, like a Win32 mutex.
      if (state->abandoned) {
        state->abandoned = false;
        state->held = true;
        state->ownerId = m_instanceId;
        UINT64 currentKey = state->key;
        ReleaseSRWLockExclusive(&state->lock);

        {
          std::lock_guard<std::mutex> guard(s_stateMutex);
          s_abandoned.erase(state->id);
        }

        Increment(s_acquireSuccess);
        TraceOp("Acquire", state->id, m_instanceId, Key,
          currentKey, true, m_instanceId, "WAIT_ABANDONED", GetTickCount64() - start);
        return WAIT_ABANDONED;
      }

      if (state->held && state->ownerId == m_instanceId) {
        UINT64 currentKey = state->key;
        ReleaseSRWLockExclusive(&state->lock);

        Increment(s_acquireInvalid);
        TraceOp("Acquire", state->id, m_instanceId, Key,
          currentKey, true, m_instanceId, "INVALID_CALL");
        return DXGI_ERROR_INVALID_CALL;
      }

      if (!state->held && state->key == Key) {
        state->held = true;
        state->ownerId = m_instanceId;
        ReleaseSRWLockExclusive(&state->lock);

        ULONGLONG elapsed = GetTickCount64() - start;
        Increment(s_acquireSuccess);
        Increment(s_waitTotalMs, elapsed);
        UpdateMax(s_waitMaxMs, elapsed);

        TraceOp("Acquire", state->id, m_instanceId, Key,
          Key, true, m_instanceId, "S_OK", elapsed);
        return S_OK;
      }

      UINT64 currentKey = state->key;
      bool held = state->held;
      UINT64 ownerId = state->ownerId;

      ULONGLONG elapsed = GetTickCount64() - start;
      DWORD waitMs = INFINITE;

      if (timeout != INFINITE) {
        if (elapsed >= timeout) {
          ReleaseSRWLockExclusive(&state->lock);

          Increment(s_acquireTimeout);
          Increment(s_waitTotalMs, elapsed);
          UpdateMax(s_waitMaxMs, elapsed);

          TraceOp("Acquire", state->id, m_instanceId, Key,
            currentKey, held, ownerId, "TIMEOUT", elapsed);
          return HRESULT(WAIT_TIMEOUT);
        }

        waitMs = DWORD(timeout - elapsed);
      }

      BOOL ok = SleepConditionVariableSRW(&state->cond, &state->lock, waitMs, 0);
      DWORD error = ok ? ERROR_SUCCESS : GetLastError();

      ReleaseSRWLockExclusive(&state->lock);

      if (!ok && error != ERROR_TIMEOUT) {
        // The wait failed for an unexpected reason. Do not spin on it and
        // do not pretend that the acquisition succeeded.
        Logger::err(str::format(
          "D3D11KeyedMutex: Failed to wait for key ", Key,
          ", error ", error));

        Increment(s_acquireTimeout);
        TraceOp("Acquire", state->id, m_instanceId, Key,
          currentKey, held, ownerId, "FAILED", GetTickCount64() - start);
        return E_FAIL;
      }

      if (!ok && error == ERROR_TIMEOUT && timeout != INFINITE)
        continue;

      if (!warned && GetTickCount64() - start >= 5000) {
        Logger::warn(str::format(
          "D3D11KeyedMutex: Waiting for key ", Key,
          ", current key ", currentKey,
          " (handle 0x", std::hex, state->id,
          ", ", std::dec, GetTickCount64() - start, " ms)"));

        warned = true;
      }
    }
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::ReleaseSync(
          UINT64                  Key) {
    D3D11KeyedMutexState* state = m_state.get();

    // Verify ownership and mark the mutex as being released, so that a
    // second thread cannot drain or publish a key concurrently.
    AcquireSRWLockExclusive(&state->lock);

    bool owned = state->held
              && state->ownerId == m_instanceId
              && !state->releasing;

    if (!owned) {
      UINT64 currentKey = state->key;
      bool held = state->held;
      UINT64 ownerId = state->ownerId;
      ReleaseSRWLockExclusive(&state->lock);

      Increment(s_releaseInvalid);
      TraceOp("Release", state->id, m_instanceId, Key,
        currentKey, held, ownerId, "INVALID_CALL");
      return E_FAIL;
    }

    state->releasing = true;
    ReleaseSRWLockExclusive(&state->lock);

    ULONGLONG start = GetTickCount64();

    // Make sure that all GPU work using the shared resource is submitted
    // and completed before the texture is handed to the next owner, just
    // like a real keyed mutex would do. The state lock must not be held
    // while waiting for the GPU.
    if (m_drain) {
      TraceOp("Drain", state->id, m_instanceId, Key,
        0, true, m_instanceId, "Begin");

      m_drain();

      ULONGLONG drainTime = GetTickCount64() - start;
      Increment(s_drainCount);
      Increment(s_drainTotalMs, drainTime);
      UpdateMax(s_drainMaxMs, drainTime);

      TraceOp("Drain", state->id, m_instanceId, Key,
        0, true, m_instanceId, "End", drainTime);
    }

    AcquireSRWLockExclusive(&state->lock);

    state->key = Key;
    state->held = false;
    state->ownerId = 0;
    state->releasing = false;
    WakeAllConditionVariable(&state->cond);

    ReleaseSRWLockExclusive(&state->lock);

    ULONGLONG elapsed = GetTickCount64() - start;

    Increment(s_releaseSuccess);
    TraceOp("Release", state->id, m_instanceId, Key,
      Key, false, 0, "S_OK", elapsed);
    return S_OK;
  }

}
