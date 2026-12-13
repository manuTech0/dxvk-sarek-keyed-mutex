#include "d3d11_keyed_mutex.h"

#include "../util/log/log.h"

#include <cstdio>
#include <map>
#include <mutex>

namespace dxvk {

  struct D3D11KeyedMutexState {
    HANDLE mutex   = NULL;
    HANDLE event   = NULL;
    HANDLE mapping = NULL;
    UINT64* key    = nullptr;
  };

  namespace {

    // Shared state is kept alive for the entire process lifetime.
    // The exporting and the importing texture must see the same
    // state even if one of them is destroyed before the other one
    // gets created.
    std::mutex s_stateMutex;
    std::map<UINT64, std::shared_ptr<D3D11KeyedMutexState>> s_states;

    std::shared_ptr<D3D11KeyedMutexState> GetState(HANDLE sharedHandle) {
      std::lock_guard<std::mutex> lock(s_stateMutex);

      UINT64 id = UINT64(uintptr_t(sharedHandle));

      auto entry = s_states.find(id);
      if (entry != s_states.end())
        return entry->second;

      auto state = std::make_shared<D3D11KeyedMutexState>();

      wchar_t name[64];
      swprintf(name, 64, L"Local\\dxvk-km-%016llx-mutex", (unsigned long long)id);
      state->mutex = CreateMutexW(nullptr, FALSE, name);

      swprintf(name, 64, L"Local\\dxvk-km-%016llx-event", (unsigned long long)id);
      state->event = CreateEventW(nullptr, FALSE, FALSE, name);

      swprintf(name, 64, L"Local\\dxvk-km-%016llx-memory", (unsigned long long)id);
      state->mapping = CreateFileMappingW(
        INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(UINT64), name);
      BOOL existed = GetLastError() == ERROR_ALREADY_EXISTS;

      if (state->mapping != NULL) {
        state->key = static_cast<UINT64*>(MapViewOfFile(
          state->mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(UINT64)));

        if (state->key != nullptr && !existed)
          *state->key = 0;
      }

      if (state->mutex == NULL || state->event == NULL || state->key == nullptr)
        Logger::warn("D3D11KeyedMutex: Failed to initialize shared state");

      s_states[id] = state;
      return state;
    }

  }

  D3D11KeyedMutex::D3D11KeyedMutex(HANDLE SharedHandle)
  : m_state(GetState(SharedHandle)) {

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
    if (m_state->mutex == NULL || m_state->key == nullptr)
      return S_OK;

    DWORD start = GetTickCount();

    for (;;) {
      if (WaitForSingleObject(m_state->mutex, INFINITE) != WAIT_OBJECT_0)
        return E_FAIL;

      UINT64 currentKey = *m_state->key;
      ReleaseMutex(m_state->mutex);

      if (currentKey == Key)
        return S_OK;

      DWORD elapsed = GetTickCount() - start;
      DWORD remaining = dwMilliseconds;

      if (dwMilliseconds != INFINITE) {
        if (elapsed >= dwMilliseconds)
          return DXGI_ERROR_WAIT_TIMEOUT;
        remaining = dwMilliseconds - elapsed;
      }

      if (m_state->event != NULL
       && WaitForSingleObject(m_state->event, remaining) == WAIT_TIMEOUT
       && dwMilliseconds != INFINITE)
        return DXGI_ERROR_WAIT_TIMEOUT;
    }
  }


  HRESULT STDMETHODCALLTYPE D3D11KeyedMutex::ReleaseSync(
          UINT64                  Key) {
    if (m_state->mutex == NULL || m_state->key == nullptr)
      return S_OK;

    if (WaitForSingleObject(m_state->mutex, INFINITE) != WAIT_OBJECT_0)
      return E_FAIL;

    *m_state->key = Key;

    if (m_state->event != NULL)
      SetEvent(m_state->event);

    ReleaseMutex(m_state->mutex);
    return S_OK;
  }

}
