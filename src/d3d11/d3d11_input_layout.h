#pragma once

#include <mutex>
#include <string>
#include <vector>

#include "d3d11_device_child.h"
#include "d3d11_quad_subdivision.h"

#include "../d3d10/d3d10_input_layout.h"

namespace dxvk {
  
  class D3D11Device;

  class D3D11InputLayout : public D3D11DeviceChild<ID3D11InputLayout> {
    
  public:
    
    D3D11InputLayout(
            D3D11Device*          pDevice,
            uint32_t              numAttributes,
      const DxvkVertexAttribute*  pAttributes,
            uint32_t              numBindings,
      const DxvkVertexBinding*    pBindings);
    
    ~D3D11InputLayout();
    
    HRESULT STDMETHODCALLTYPE QueryInterface(
            REFIID                riid,
            void**                ppvObject) final;

    uint32_t GetAttributeCount() const {
      return m_attributeCount;
    }

    uint32_t GetBindingCount() const {
      return m_bindingCount;
    }

    DxvkVertexInput GetInput(uint32_t Index) const {
      return m_inputs[Index];
    }

    void StoreInputSignature(const void* signature, size_t size,
      const D3D11_INPUT_ELEMENT_DESC* elements, uint32_t activeAttributes);

    void PrepareQuadMetadata() const;

    mutable uint32_t quadPositionAttribute = MaxNumVertexAttributes;
    mutable Sha1Hash quadSignature = Sha1Digest();
    mutable std::array<D3D11QuadAttribute, MaxNumVertexAttributes> quadAttributes = { };
    struct QuadAttributeDescription {
      std::string semantic;
      uint32_t semanticIndex;
      DXGI_FORMAT format;
    };
    std::vector<QuadAttributeDescription> quadAttributeDescriptions;

    bool Compare(
      const D3D11InputLayout*     pOther) const;
    
    D3D10InputLayout* GetD3D10Iface() {
      return &m_d3d10;
    }
    
  private:

    mutable std::once_flag m_quadMetadataReady;
    mutable std::vector<uint8_t> m_inputSignature;

    uint32_t m_attributeCount = 0;
    uint32_t m_bindingCount = 0;

    std::array<DxvkVertexInput, MaxNumVertexAttributes + MaxNumVertexBindings> m_inputs = { };

    D3D10InputLayout m_d3d10;

    D3DDestructionNotifier m_destructionNotifier;
    
  };
  
}
