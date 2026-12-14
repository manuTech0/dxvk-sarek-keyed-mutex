#pragma once

#include "d3d11_include.h"

#include "../dxvk/dxvk_device.h"

#include <atomic>
#include <memory>

namespace dxvk {

  class D3D11Device;
  struct D3D11KeyedMutexState;

  /**
   * \brief Minimal IDXGIKeyedMutex implementation
   *
   * Implements keyed mutex semantics for shared textures using
   * Win32 synchronization primitives. The state is shared between
   * the exporting and the importing texture, which are identified
   * by the numeric value of the D3D11 shared handle.
   */
  class D3D11KeyedMutex final : public IDXGIKeyedMutex {

  public:

    D3D11KeyedMutex(
            HANDLE                  SharedHandle,
            D3D11Device*            pDevice,
            Rc<DxvkImage>           pImage);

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

    std::shared_ptr<D3D11KeyedMutexState> m_state;

    UINT64 m_instanceId = 0;

    std::atomic<bool> m_owned = { false };

    D3D11Device* m_device = nullptr;

    Rc<DxvkImage> m_image;

  };

}
