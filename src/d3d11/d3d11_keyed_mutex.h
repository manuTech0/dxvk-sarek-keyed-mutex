#pragma once

#include "d3d11_include.h"

#include "../util/com/com_private_data.h"

#include <atomic>
#include <functional>
#include <memory>

namespace dxvk {

  struct D3D11KeyedMutexState;

  /**
   * \brief Minimal IDXGIKeyedMutex implementation
   *
   * Implements keyed mutex semantics for shared textures using
   * Win32 synchronization primitives. The state is shared between
   * the exporting and the importing texture, which are identified
   * by the numeric value of the D3D11 shared handle.
   *
   * The optional drain callback is invoked before a key is
   * published on release; it is used to wait for GPU work using
   * the shared resource. It must not call back into the mutex.
   *
   * Lock order:
   *   - s_stateMutex (state map) is only held inside GetState.
   *   - state->lock is never held while taking s_stateMutex.
   *   - state->lock is never held while running the drain callback.
   */
  class D3D11KeyedMutex final : public IDXGIKeyedMutex {

  public:

    using DrainCallback = std::function<void()>;

    D3D11KeyedMutex(
            ID3D11Device*           pDevice,
            HANDLE                  SharedHandle,
            DrainCallback&&         Drain);

    ~D3D11KeyedMutex();

    ULONG STDMETHODCALLTYPE AddRef();

    ULONG STDMETHODCALLTYPE Release();

    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID                  riid,
            void**                  ppvObject);

    HRESULT STDMETHODCALLTYPE GetPrivateData(
            REFGUID                 Name,
            UINT*                   pDataSize,
            void*                   pData);

    HRESULT STDMETHODCALLTYPE SetPrivateData(
            REFGUID                 Name,
            UINT                    DataSize,
      const void*                   pData);

    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(
            REFGUID                 Name,
      const IUnknown*               pUnknown);

    HRESULT STDMETHODCALLTYPE GetParent(
            REFIID                  riid,
            void**                  ppParent);

    HRESULT STDMETHODCALLTYPE GetDevice(
            REFIID                  riid,
            void**                  ppDevice);

    HRESULT STDMETHODCALLTYPE AcquireSync(
            UINT64                  Key,
            DWORD                   dwMilliseconds);

    HRESULT STDMETHODCALLTYPE ReleaseSync(
            UINT64                  Key);

  private:

    std::atomic<uint32_t> m_refCount = { 0u };

    Com<ID3D11Device> m_device;

    std::shared_ptr<D3D11KeyedMutexState> m_state;

    UINT64 m_instanceId = 0;

    DrainCallback m_drain;

    ComPrivateData m_privateData;

  };

}
