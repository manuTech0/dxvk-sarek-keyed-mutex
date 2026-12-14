#include "d3d11_keyed_mutex.h"

#include "d3d11_context_imm.h"
#include "d3d11_device.h"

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
  };

  namespace {

    // The state is shared by every texture that refers to the same
    // shared handle. It is held weakly by the map so that it goes
    // away together with the last texture using it, which keeps a
    // recycled handle from inheriting a stale key.
    std::mutex s_stateMutex;
    std::unordered_map<UINT64, std::weak_ptr<D3D11KeyedMutexState>> s_states;

    std::atomic<UINT64> s_instanceCounter = { 0u };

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

      auto state = std::make_shared<D3D11KeyedMutexState>();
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

    void TraceTexture(
            UINT64                id,
            UINT64                instance,
      const DxvkImageCreateInfo&  info,
            bool                  created) {
      if (!TraceEnabled())
        return;

      Logger::info(str::format(
        "D3D11KeyedMutex: Texture",
        " tid ", GetCurrentThreadId(),
        " handle 0x", std::hex, id, std::dec,
        " instance ", instance,
        " extent ", info.extent.width, "x", info.extent.height,
        " format ", uint32_t(info.format),
        " state ", created ? "new" : "shared"));
    }

  }

  D3D11KeyedMutex::D3D11KeyedMutex(
          HANDLE                  SharedHandle,
          D3D11Device*            pDevice,
          Rc<DxvkImage>           pImage)
  : m_instanceId(++s_instanceCounter),
    m_device(pDevice),
    m_image(std::move(pImage)) {
    bool created = false;
    m_state = GetState(SharedHandle, created);

    TraceTexture(m_state->id, m_instanceId, m_image->info(), created);
    TraceOp("Create", m_state->id, m_instanceId, 0,
      m_state->key, m_state->held, m_state->ownerId, "OK");
  }


  D3D11KeyedMutex::~D3D11KeyedMutex() {
    TraceOp("Destroy", m_state->id, m_instanceId, 0,
      m_state->key, m_state->held, m_state->ownerId,
      m_owned.load(std::memory_order_acquire) ? "OWNED" : "OK");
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

    if (m_owned.load(std::memory_order_acquire)) {
      TraceOp("Acquire", state->id, m_instanceId, Key,
        state->key, state->held, state->ownerId, "INVALID_CALL");
      return DXGI_ERROR_INVALID_CALL;
    }

    DWORD maxWait = GetMaxWait();
    DWORD timeout = dwMilliseconds;

    if (maxWait != 0 && (timeout == INFINITE || timeout > maxWait))
      timeout = maxWait;

    ULONGLONG start = GetTickCount64();
    bool warned = false;

    for (;;) {
      AcquireSRWLockExclusive(&state->lock);

      if (!state->held && state->key == Key) {
        state->held = true;
        state->ownerId = m_instanceId;
        ReleaseSRWLockExclusive(&state->lock);

        m_owned.store(true, std::memory_order_release);
        TraceOp("Acquire", state->id, m_instanceId, Key,
          Key, true, m_instanceId, "S_OK", GetTickCount64() - start);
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

          TraceOp("Acquire", state->id, m_instanceId, Key,
            currentKey, held, ownerId, "TIMEOUT", elapsed);
          return DXGI_ERROR_WAIT_TIMEOUT;
        }

        waitMs = DWORD(timeout - elapsed);
      }

      BOOL ok = SleepConditionVariableSRW(&state->cond, &state->lock, waitMs, 0);
      DWORD error = ok ? ERROR_SUCCESS : GetLastError();

      ReleaseSRWLockExclusive(&state->lock);

      if (!ok && error == ERROR_TIMEOUT && timeout != INFINITE) {
        TraceOp("Acquire", state->id, m_instanceId, Key,
          currentKey, held, ownerId, "TIMEOUT", GetTickCount64() - start);
        return DXGI_ERROR_WAIT_TIMEOUT;
      }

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

    if (!m_owned.load(std::memory_order_acquire)) {
      TraceOp("Release", state->id, m_instanceId, Key,
        state->key, state->held, state->ownerId, "INVALID_CALL");
      return DXGI_ERROR_INVALID_CALL;
    }

    ULONGLONG start = GetTickCount64();

    // Make sure that all GPU work using the shared resource is submitted
    // and completed before the texture is handed to the next owner, just
    // like a real keyed mutex would do.
    if (m_device != nullptr && m_image != nullptr) {
      D3D11ImmediateContext* context = m_device->GetContext();

      if (context != nullptr) {
        TraceOp("Drain", state->id, m_instanceId, Key,
          state->key, state->held, state->ownerId, "Begin");

        D3D10DeviceLock lock = context->LockContext();
        context->WaitForResource(
          m_image, DxvkCsThread::SynchronizeAll, D3D11_MAP_READ_WRITE, 0);

        TraceOp("Drain", state->id, m_instanceId, Key,
          state->key, state->held, state->ownerId, "End", GetTickCount64() - start);
      }
    }

    AcquireSRWLockExclusive(&state->lock);

    state->key = Key;
    state->held = false;
    state->ownerId = 0;
    WakeAllConditionVariable(&state->cond);

    ReleaseSRWLockExclusive(&state->lock);

    m_owned.store(false, std::memory_order_release);
    TraceOp("Release", state->id, m_instanceId, Key,
      Key, false, 0, "S_OK", GetTickCount64() - start);
    return S_OK;
  }

}
