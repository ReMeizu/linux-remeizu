.. SPDX-License-Identifier: GPL-2.0-only

===================================
MediaTek CCCI modem file system ABI
===================================

The modem baseband keeps its NVRAM (calibration data, IMEI, per-SIM
settings) on a file system that only it can see.  It reaches that file
system through the ``/dev/ccci_fs`` character port, whose RX channel is
``CCCI_FS_RX`` (14) and TX channel ``CCCI_FS_TX`` (15).  The
``ccci_fsd`` daemon serves the requests on the application processor.

The values below are the modem ABI: changing them breaks every released
baseband.

Frame layout
============

Every frame starts with the 16 byte CCCI header (``struct ccci_msg``,
``include/linux/mtk_ccci.h``) and is followed by exactly one request::

	0   __le32 data[0]		peer address, copied back untouched
	4   __le32 data[1]		total frame length, header included
	8   __le16 channel		CCCI_FS_RX (14) or CCCI_FS_TX (15)
	10  __le16 seq_num		15 bit sequence number, bit 15 is
					the modem assert flag
	12  __le32 reserved		unused for the FS channel
	16  __le32 buffer_slot		0 .. FS_MAX_OPEN_FILES - 1
	20  __le32 op_id		FS_CCCI_OP_*
	24  __le32 arg_num		0 .. FS_MAX_ARG_NUM
	28  ...				arg_num length prefixed values

Each argument is a ``__le32 len`` followed by ``len`` bytes of data.  A
path is a NUL terminated string, a scalar is one to four bytes in the
modem byte order, a buffer is the raw payload of a read or write.

The largest frame is ``28 + 6 * 4 + FS_MAX_BUF_SIZE`` bytes; a port read()
never splits a frame, it returns one whole request.

Opcodes
=======

=====================  ====================================================
value                  meaning
=====================  ====================================================
``0x1001`` OPEN        open a file, arguments: path, flags, mode; the
                       daemon answers with the handle
``0x1002`` SEEK        handle, offset, whence
``0x1003`` READ        handle, length
``0x1004`` WRITE       handle, data
``0x1005`` CLOSE       handle
``0x1006`` CLOSE_ALL   closes every open file of the slot
``0x1007`` CREATEDIR   path
``0x1008`` REMOVEDIR   path
``0x1009`` GETFILESIZE path or handle
``0x100a`` GETFOLDER   path
``0x100b`` RENAME      old path, new path
``0x100c`` DELETE      path
``0x100d`` COUNT       path
``0x100e`` GETDISKINFO -
``0x100f`` XDELETE     extended delete
``0x1010`` OPENHINT    open with a cache hint
``0x1011`` FINDFIRST   iterate over a directory
``0x1012`` RESTORE     restore a file
``0x1013`` CMPT_READ   compact read, action bitmap, variant A
``0x1014`` OTP_READ    read the OTP partition
``0x1015`` CMPT_READ_V2 compact open + size + seek + read + close
=====================  ====================================================

Compact read bitmap: bit 0 open, bit 1 get file size, bit 2 seek, bit 3
read, bit 4 close.  A full ``CMPT_READ_V2`` (open, size, seek, read and
close) uses the value 31.

Modem file flags
================

``0x00000000`` read/write, ``0x00000100`` read only, ``0x00010000`` create,
``0x00020000`` create always.

Answers
=======

``0`` success, ``-1`` reserved, ``-2`` bad parameter, ``-3`` invalid file
name, ``-9`` file not found, ``-11`` invalid handle, ``-16`` access denied,
``-19`` path not found, ``-23`` disk full.

Path mapping
============

The daemon maps the modem drive letters onto host trees::

	Z:\...	/mnt/vendor/nvdata	(/data/nvram on older layouts)
	Y:\...	/mnt/vendor/protect_f
	X:\...	/mnt/vendor/protect_s

The kernel does not interpret paths: it only moves frames between the
modem and the port, so a daemon can implement any mapping it likes.
