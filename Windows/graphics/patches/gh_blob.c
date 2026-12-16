#include <windows.h>
#include "vkr_renderer.h"
#include "mman_win32.h"
#include "util/os_file.h"

void *gh_venus_blob(uint32_t context, uint32_t id, uint64_t memory, uint32_t size);

__declspec(dllexport) void *
gh_venus_blob(uint32_t context, uint32_t id, uint64_t memory, uint32_t size)
{
   enum virgl_resource_fd_type type;
   struct virgl_resource_vulkan_info info;
   uint32_t flags;
   int fd;
   if (!vkr_renderer_create_resource(context, id, memory, size,
       VIRGL_RENDERER_BLOB_FLAG_USE_MAPPABLE, &type, &fd, &flags, &info))
      return NULL;

   void *mapping;
   if (type == VIRGL_RESOURCE_FD_SHM) {
      mapping = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (mapping == MAP_FAILED)
         mapping = NULL;
   } else {
      HANDLE section = os_get_win32_handle_from_fd(fd);
      mapping = MapViewOfFile(section, FILE_MAP_READ, 0, 0, size);
   }
   os_close_fd(fd);
   if (!mapping)
      vkr_renderer_destroy_resource(context, id);
   return mapping;
}
