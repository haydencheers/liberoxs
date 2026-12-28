// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Read into Mesa's wsi_common_win32.cpp (gpu/venus/venus.cmake). Mesa does not say when a window has
 * another size than its pictures. Drivers for Windows do, and DXVK counts on it: without it a game that
 * goes full screen keeps the size it started with. The picture is good to draw on still (suboptimal),
 * so that Zink, which looks at the size itself, goes on as before.
 */
static VkResult
wsi_win32_acquire_next_image(struct wsi_swapchain *drv_chain, const VkAcquireNextImageInfoKHR *info, uint32_t *image_index)
{
   struct wsi_win32_swapchain *chain = (struct wsi_win32_swapchain *)drv_chain;
   VkResult result = wsi_win32_acquire_any_image(drv_chain, info, image_index);
   RECT r;

   if (result == VK_SUCCESS && GetClientRect(chain->wnd, &r) && r.right > 0 && r.bottom > 0 &&
       ((uint32_t)r.right != chain->extent.width || (uint32_t)r.bottom != chain->extent.height))
      return VK_SUBOPTIMAL_KHR;
   return result;
}

/*
 * Mesa keeps the window's DC from the beginning. LiberNT's kernel does not tell such a DC when a window of another program comes in front
 * (docs/upstream-bugs.md), so each picture was drawn over that window. A DC taken anew knows.
 */
static BOOL
lx_window_blt(HWND wnd, int x, int y, int width, int height, HDC from, int from_x, int from_y, int from_width, int from_height, DWORD rop)
{
   HDC dc = GetDC(wnd);
   BOOL done = dc && StretchBlt(dc, x, y, width, height, from, from_x, from_y, from_width, from_height, rop);

   if (dc)
      ReleaseDC(wnd, dc);
   return done;
}
