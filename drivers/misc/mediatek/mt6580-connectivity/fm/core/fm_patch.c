/* fm_patch.c
 *
 * (C) Copyright 2011
 * MediaTek <www.MediaTek.com>
 * Hongcheng <hongcheng.xia@MediaTek.com>
 *
 * FM Radio Driver -- patch functions
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */
#include <linux/firmware.h>
#include <linux/string.h>

#include "fm_typedef.h"
#include "fm_patch.h"

fm_s32 fm_file_read(const fm_s8 *name, fm_u8 *dst, fm_s32 len, fm_s32 offset)
{
	const struct firmware *fw;
	struct device *dev = fm_firmware_device();
	int ret;

	if (!dev)
		return -ENOENT;
	if (len < 0 || offset < 0)
		return -EINVAL;

	ret = request_firmware_direct(&fw, name, dev);
	if (ret)
		return ret;
	if (offset > fw->size || fw->size - offset > len) {
		ret = -EFBIG;
	} else {
		ret = fw->size - offset;
		memcpy(dst, fw->data + offset, ret);
	}
	release_firmware(fw);
	return ret;
}

fm_s32 fm_file_exist(const fm_s8 *name)
{
	const struct firmware *fw;
	struct device *dev = fm_firmware_device();
	int ret;

	if (!dev)
		return -ENOENT;
	ret = request_firmware_direct(&fw, name, dev);
	if (!ret) {
		if (!fw->size)
			ret = -ENOENT;
		release_firmware(fw);
	}
	return ret;
}
