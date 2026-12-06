#pragma once

// Materiais de superfície genéricos (LabPBR 1.3) para o caminho DX11. A libultraship não conhece nenhuma cena nem
// textura: o host instala um provider que resolve a textura desenhada num id de material e entrega os PNG dos mapas.
// Sem provider instalado nada é armado e o desenho é o original.

// Opção de depuração do renderer: grava o buffer de material (normal/specular) lido por passes do mundo.
#define FAST_SURFACE_MATERIAL_BUFFER_CVAR "gDeveloperTools.SurfaceMaterialBuffer"
// Subcomandos de FAST_GFX_WORLD_POSTPROCESS. BEGIN leva as componentes do sol em 10 bits com sinal.
#define FAST_WORLD_SURFACE_MATERIALS_BEGIN 10
#define FAST_WORLD_SURFACE_MATERIALS_END 11

#if defined(__cplusplus) && defined(_WIN32) && defined(ENABLE_DX11)
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

struct ID3D11DepthStencilView;
struct ID3D11DeviceContext;
struct ID3D11RenderTargetView;
struct ID3D11ShaderResourceView;

namespace Fast {
class GfxRenderingAPIDX11;

inline constexpr uint64_t SurfaceMaterialShaderBit = uint64_t{ 1 } << 35;

// 0 = sem material.
using SurfaceMaterialId = uint64_t;

inline constexpr uint32_t SurfaceMaterialClampU = 1u;
inline constexpr uint32_t SurfaceMaterialClampV = 2u;
inline constexpr uint32_t SurfaceMaterialCutout = 4u; // combiner texture_edge (recorte), não blending

struct SurfaceMaterialQuery {
    std::string_view texture; // caminho do recurso, sem __OTR__
    uint32_t width = 0, height = 0;
    uint32_t flags = 0; // SurfaceMaterial*
};

struct SurfaceMaterialProvider {
    // Na thread do replay. Devolve 0 quando nenhum material casa.
    SurfaceMaterialId (*resolve)(const SurfaceMaterialQuery& query) = nullptr;
    // PNG do mapa normal (specular = false) ou specular; false = ausente. Chamado só no preparo do material.
    bool (*loadMap)(SurfaceMaterialId id, bool specular, std::vector<uint8_t>& png) = nullptr;
};
void SetSurfaceMaterialProvider(const SurfaceMaterialProvider& provider);
bool SurfaceMaterialsAvailable();
const SurfaceMaterialProvider& GetSurfaceMaterialProvider();
// O registro do host mudou: os mapas em cache são descartados no próximo preparo.
void InvalidateSurfaceMaterialMaps();

struct SurfaceMaterialLighting {
    float eye[4];
    // w = 1 quando o eixo T dos mapas usa clamp (tile cmt clamp).
    float sun[4];
};

bool PrepareSurfaceMaterial(GfxRenderingAPIDX11& renderer, SurfaceMaterialId material);
void SetSurfaceMaterialDraw(SurfaceMaterialId material, const SurfaceMaterialLighting& lighting);
struct SurfaceMaterialViews {
    // RG normal do mundo em octaedro [0,1], B oclusão ambiente, A = profundidade + 1; zero = sem amostra.
    ID3D11ShaderResourceView* normal = nullptr;
    // RGB F0 linear, A rugosidade perceptual. Ver normal.a para validade.
    ID3D11ShaderResourceView* specular = nullptr;
};

// Emprestado para o replay atual e os anexos de framebuffer correspondentes.
SurfaceMaterialViews ReadSurfaceMaterialBuffer(ID3D11DeviceContext& context, ID3D11RenderTargetView* color,
                                               ID3D11DepthStencilView* depth);
} // namespace Fast
#endif
