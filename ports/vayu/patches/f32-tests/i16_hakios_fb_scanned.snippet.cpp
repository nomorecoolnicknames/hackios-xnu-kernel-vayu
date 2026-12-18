/*
 * hakios_fb_scanned(): what the 8796 tree has no SweetFramebuffer.cpp to export -- the buffer on scanout, and its
 * geometry, for vayu_usbnet_ecm.c's frame stream (vayu_fbstream=1, TCP 5144) and for anything else that wants to
 * look at the panel.
 *
 * Append this to iokit/Kernel/arm/MiniIOMobileFramebuffer.cpp, at file scope after IOMobileFramebuffer::start()
 * (the function below is where vinfo is first filled in; vinfo is that file's own, as the slice of its start()
 * shows: "fBase = (uint8_t *) vinfo.v_baseaddr"). If this tree keeps vinfo as a member of the class rather than
 * the file's, the same body works as a static member or with the instance's pointer in its place.
 *
 * 1 when there is a buffer to read -- BGRA8888, 32 bits a pixel, rowbytes from one row to the next, the shape
 * vayu_fbstream.h's vayu_fbs_downsample_rgb565() takes -- and 0 before the framebuffer has started or with a
 * depth this does not understand. Read only: it hands out the address, and writes nothing anywhere.
 */
extern "C" int
hakios_fb_scanned(uintptr_t *base, uint32_t *width, uint32_t *height, uint32_t *rowbytes, unsigned *index)
{
	if (vinfo.v_baseaddr == 0 || vinfo.v_depth != 32) {
		return 0;
	}
	*base = (uintptr_t)vinfo.v_baseaddr;
	*width = vinfo.v_width;
	*height = vinfo.v_height;
	*rowbytes = vinfo.v_rowbytes;
	*index = 0;
	return 1;
}
