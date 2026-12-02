#pragma once

// Caché persistente de pipelines Vulkan (un VkPipelineCache por VkDevice, guardado en disco).
// Evita recompilar todos los pipelines gráficos en cada sesión (tirones al crear pipelines nuevos).

#include <vulkan/vulkan.h>

#include <string>

namespace hyperplay::gfx::pipecache {

// Directorio donde se guarda "vk_pipelines.bin" (se crea si falta). Hilo-seguro.
void setDirectory(const std::string& dir);

// Devuelve (creando de forma perezosa) el VkPipelineCache del dispositivo.
// VK_NULL_HANDLE si algo falla: el llamador se comporta como antes.
VkPipelineCache get(VkDevice device, PFN_vkGetDeviceProcAddr gdpa);

// Llamar tras cada creación correcta de pipeline: marca la caché como sucia.
void noteCreated(VkDevice device);

}  // namespace hyperplay::gfx::pipecache
