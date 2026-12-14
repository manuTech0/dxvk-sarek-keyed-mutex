#include "d3d11_keyed_mutex.h"

#include "../util/log/log.h"

#include <map>
#include <mutex>

namespace dxvk {

  struct D3D11KeyedMutexState {
    SRWLOCK           lock = { };
    CONDITION_VARIABLE cond = { };
    UINT64            key = 0;
    UINT64            id = 0;
  };

  namespace {

    // The state is shared by every texture that refers to the same
    // shared handle. It is held weakly by the map so that it goes
    // away together with the last texture using it, which keeps a
    // recycled handle from inheriting a stale key.
    std::mutex s_stateMutex;
    std::map<UINT64, std::weak_ptr<D3D11KeyedMutexState>> s_states;

    std::shared_ptr<D3D11KeyedMutexState> GetState(HANDLE sharedHandle) {
      std::lock_guard<std::mutex> guard(s_stateMutex);

      UINT64 id = UINT64(uintptr_t(sharedHandle));

      for (auto it = s_states.begin(); it != s_states.end(); ) {
        if (it->second.expired())
          it = s_states.erase(it);
        else
          ++it;
      }

      auto entry = s_states.find(id);
      if (entry != s_states.end()) {
        if (auto state = entry->second.lock())
          return state;
      }

      auto state = std::make_shared<D3D11KeyedMutexState>();
      state->id = id;

      s_states[id] = state;
      return state;
    }

  }

  D3D11KeyedMutex::D3D11KeyedMutex(HANDLE SharedHandle)
  : m_state(GetState(SharedHandle)) {
    Logger::debug(str::format(
      "D3D11KeyedMutex: Created for shared handle 0x", std::hex, m_state->id));
  }


  D3D11KeyedMutex::~D3D11KeyedMutex() {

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
    return DXGI_ERROR_NOT_FOUND;
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::SetPrivateData(
          REFGUID                 Name,
          UINT                    DataSize,
    const void*                   pData) {
    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::SetPrivateDataInterface(
          REFGUID                 Name,
    const IUnknown*               pUnknown) {
    return S_OK;
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::GetParent(
          REFIID                  riid,
          void**                  ppParent) {
    if (ppParent != nullptr)
      *ppParent = nullptr;

    return E_NOINTERFACE;
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::GetDevice(
          REFIID                  riid,
          void**                  ppDevice) {
    if (ppDevice != nullptr)
      *ppDevice = nullptr;

    return E_NOINTERFACE;
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::AcquireSync(
          UINT64                  Key,
          DWORD                   dwMilliseconds) {
    D3D11KeyedMutexState* state = m_state.get();

    DWORD start = GetTickCount();
    bool warned = false;

    for (;;) {
      AcquireSRWLockExclusive(&state->lock);

      if (state->key == Key) {
        ReleaseSRWLockExclusive(&state->lock);
        return S_OK;
      }

      DWORD elapsed = GetTickCount() - start;
      DWORD waitMs = INFINITE;

      if (dwMilliseconds != INFINITE) {
        if (elapsed >= dwMilliseconds) {
          UINT64 currentKey = state->key;
          ReleaseSRWLockExclusive(&state->lock);

          Logger::debug(str::format(
            "D3D11KeyedMutex: Timeout waiting for key ", Key,
            ", current key ", currentKey,
            " (handle 0x", std::hex, state->id, ")"));

          return DXGI_ERROR_WAIT_TIMEOUT;
        }

        waitMs = dwMilliseconds - elapsed;
      }

      BOOL ok = SleepConditionVariableSRW(&state->cond, &state->lock, waitMs, 0);
      DWORD error = ok ? ERROR_SUCCESS : GetLastError();

      UINT64 currentKey = state->key;
      ReleaseSRWLockExclusive(&state->lock);

      if (!ok && error == ERROR_TIMEOUT && dwMilliseconds != INFINITE)
        return DXGI_ERROR_WAIT_TIMEOUT;

      if (!warned && GetTickCount() - start >= 5000) {
        Logger::warn(str::format(
          "D3D11KeyedMutex: Waiting for key ", Key,
          ", current key ", currentKey,
          " (handle 0x", std::hex, state->id,
          ", ", std::dec, GetTickCount() - start, " ms)"));

        warned = true;
      }
    }
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::ReleaseSync(
          UINT64                  Key) {
    D3D11KeyedMutexState* state = m_state.get();

    AcquireSRWLockExclusive(&state->lock);

    state->key = Key;
    WakeAllConditionVariable(&state->cond);

    ReleaseSRWLockExclusive(&state->lock);
    return S_OK;
  }

}
