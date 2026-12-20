.. SPDX-License-Identifier: GPL-2.0-only

=============================
MediaTek MD1 modem (CCCI) ABI
=============================

The ECCCI driver suite (``drivers/misc/mediatek/eccci/``) drives the MD1
cellular modem found in the MediaTek MT6735/MT6737M, MT6750/MT6753/MT6755
and MT6797 SoCs. The Android baseband stack (``md_init``, ``rild``,
``ccci_fsd``, ``mdlogger``, the META and audio HALs) talks to it through a
mix of character devices, network interfaces and ioctls. The numeric values
below are the vendor ABI and must never change.

Device tree binding
===================

One node per SoC, ``mediatek,mt6735-mdcldma``, ``mediatek,mt6755-mdcldma``
or ``mediatek,mt6797-mdcldma``::

	mdcldma: mdcldma@10014000 {
		compatible = "mediatek,mt6755-mdcldma";
		reg = <0 0x10014000 0 0x1e00>,	/* AP CLDMA AO */
		      <0 0x10015000 0 0x1e00>,	/* MD CLDMA AO */
		      <0 0x1021b000 0 0x1e00>,	/* AP CLDMA PD */
		      <0 0x1021c000 0 0x1e00>,	/* MD CLDMA PD */
		      <0 0x10209000 0 0x1000>,	/* AP CCIF */
		      <0 0x1020a000 0 0x1000>;	/* MD CCIF */
		interrupts = <GIC_SPI 222 IRQ_TYPE_LEVEL_HIGH>,	/* CLDMA */
			     <GIC_SPI 139 IRQ_TYPE_LEVEL_LOW>,	/* CCIF */
			     <GIC_SPI 223 IRQ_TYPE_EDGE_FALLING>; /* MD WDT */
		mediatek,md_id = <0>;
		mediatek,cldma_capability = <6>;
		mediatek,md_smem_size = <0x100000>;
		clocks = <&infrasys CLK_INFRA_CCIF_AP>,
			 <&infrasys CLK_INFRA_CCIF_MD>,
			 <&infrasys CLK_INFRA_CLDMA_BCLK>;
		clock-names = "ccif-ap", "ccif-md", "cldma";
	};

The register windows are mandatory and ordered. ``mediatek,cldma_capability``
carries the ``MODEM_CAP_*`` bits (bit 0 ``NAPI``, bit 1 ``TXBUSY_STOP``, bit
16 ``CCMNI_DISABLE``, ...). The modem DRAM is taken from two children of
``/reserved-memory``: ``modem-md1`` (firmware plus shared memory, vendor name
``reserve-memory-ccci_md1``) and the optional ``modem-share`` (the window
``ccci_fsd`` maps directly, vendor name ``reserve-memory-ccci_share``). Both
must be ``no-map``; the driver refuses to probe without the first one.

Character devices
=================

``/dev/ccci_fs``
    Modem file system server and NVRAM service. RX channel
    ``CCCI_FS_RX`` (14), TX channel ``CCCI_FS_TX`` (15). Packets are raw
    CCCI frames: the 16 byte ``struct ccci_msg`` header followed by the
    payload. ``read()`` returns exactly one frame, ``write()`` accepts one
    or several concatenated frames (the frame length is ``data[1]`` of each
    header). The FS payload starts with ``buffer_slot``, ``op_id`` and
    ``arg_num`` followed by ``arg_num`` length-prefixed arguments; the
    opcodes are the ``FS_CCCI_OP_*`` constants of
    ``include/uapi/linux/mtk_ccci.h``.

``/dev/ttyC0``
    AT command channel (RX ``CCCI_UART1_RX`` = 6, TX
    ``CCCI_UART1_TX`` = 8). ``rild`` and ``mdlogger`` use it.

``/dev/ttyC1``
    Multiplexed IMS/AT channel (RX ``CCCI_UART2_RX`` = 10, TX
    ``CCCI_UART2_TX`` = 12).

``/dev/ccci_monitor``
    Modem monitor. Receives the modem assert and watchdog reports.

``/dev/ccci_aud``
    Voice speech IPC between the modem DSP and the audio HAL (RX
    ``CCCI_PCM_RX`` = 4, TX ``CCCI_PCM_TX`` = 5, 16 packets deep).

``/dev/ccci_ipc_0`` .. ``/dev/ccci_ipc_4``
    IPC channels between the modem and other AP subsystems (RX
    ``CCCI_IPC_RX`` = 34, TX ``CCCI_IPC_TX`` = 36). They only accept the
    ``CCCI_IPC_*`` ioctls below.

``/dev/ccci_ioctl0`` .. ``/dev/ccci_ioctl4``
    Modem wide control surface, see "Modem life cycle".

Network interfaces
==================

``ccmni0`` .. ``ccmni7`` carry the cellular IP bearers as point-to-point
devices (no Ethernet header, ``ARPHRD_PPP``). Each bearer uses its own
channel quartet, with ``n`` from 0 to 7:

======  ============  ==============================================
offset  channel       meaning
======  ============  ==============================================
0       ``20 + 4n``   RX, the modem delivered a packet for bearer n
1       ``21 + 4n``   RX ACK, flow control from the modem
2       ``22 + 4n``   TX, the stack wants to send a packet
3       ``23 + 4n``   TX ACK
======  ============  ==============================================

The interfaces only come up once the modem reached ``CCCI_STATE_READY``:
``ip link set ccmni0 up`` fails with ``ENODEV`` before that. The default
MTU is 1500 bytes, the maximum the modem accepts; the driver never
fragments or reassembles, it forwards IPv4 and IPv6 packets unchanged
between the stack and the CLDMA rings.

ioctls
======

The generic definitions live in ``include/uapi/linux/mtk_ccci.h``: the
modem ioctls use ``CCCI_IOC_MAGIC`` (``'C'``) and the IPC ioctls
``CCCI_IPC_MAGIC`` (``'P'``).

Modem life cycle
----------------

``CCCI_IOC_POWER_ON_MD`` / ``CCCI_IOC_POWER_ON_MD_REQUEST``
    ``md_init`` asks for the modem to be powered. The firmware image is
    loaded and the MD released from reset; the call returns as soon as the
    boot has been queued.

``CCCI_IOC_POWER_OFF_MD`` / ``CCCI_IOC_POWER_OFF_MD_REQUEST``
    Power the modem off and hold it in reset.

``CCCI_IOC_MD_RESET`` / ``CCCI_IOC_DO_MD_RST``
    Assert the modem reset; the firmware is reloaded from scratch.

``CCCI_IOC_FORCE_MD_ASSERT``
    Force an assert, used by ``mdlogger`` when the modem stops responding.

``CCCI_IOC_ENTER_DEEP_FLIGHT`` / ``CCCI_IOC_LEAVE_DEEP_FLIGHT``
    Deep flight mode. ``ENTER`` is only accepted while the modem is not
    ready, ``LEAVE`` powers it back on.

State and information
---------------------

``CCCI_IOC_GET_MD_STATE``
    One of ``CCCI_STATE_INVALID`` (0), ``CCCI_STATE_GATED`` (1),
    ``CCCI_STATE_BOOT_WAITING_FOR_HS1`` (2),
    ``CCCI_STATE_BOOT_WAITING_FOR_HS2`` (3), ``CCCI_STATE_READY`` (4),
    ``CCCI_STATE_EXCEPTION`` (5) or ``CCCI_STATE_RESET`` (6).

``CCCI_IOC_GET_MD_INFO``
    ``(boot_stage << 8) | state``.

``CCCI_IOC_GET_MD_TYPE`` / ``CCCI_IOC_GET_MD_EX_TYPE``
    The modem type as the vendor ``MD_LOAD_TYPE`` enumeration: 5 means a
    world phone baseband with LTE, FDD, 2G.

``CCCI_IOC_GET_MD_MEM_SIZE``
    Size of the modem shared memory window in bytes.

``CCCI_IOC_GET_MD_PROTOCOL_TYPE``
    A 16 byte string, ``"AP_TST"``.

Shared memory (``ccci_fsd``)
----------------------------

``ccci_fsd`` prefers the shared memory window over the character device.
A board without a ``modem-share`` reservation reports a zero length, which
makes the daemon fall back to ``/dev/ccci_fs``.

``CCCI_IOC_SMEM_BASE``, ``CCCI_IOC_SMEM_LEN``
    Physical address and size of the shared window.

``CCCI_IOC_SMEM_GET_STATE``
    Non zero once the modem is ready.

``CCCI_IOC_SMEM_TX_NOTIFY``, ``CCCI_IOC_SMEM_SET_STATE``,
``CCCI_IOC_SMEM_RX_POLL``
    Not supported (``EOPNOTSUPP``): the daemon always falls back to the
    CLDMA path behind ``/dev/ccci_fs`` on the boards this driver supports.

Advisories
----------

``CCCI_IOC_SIM_SWITCH``, ``CCCI_IOC_SIM_SWITCH_TYPE``,
``CCCI_IOC_STORE_SIM_MODE``, ``CCCI_IOC_GET_SIM_MODE``,
``CCCI_IOC_STORE_MD_TYPE``, ``CCCI_IOC_GET_MD_TYPE_SAVING``,
``CCCI_IOC_SET_MD_IMG_EXIST``, ``CCCI_IOC_GET_MD_IMG_EXIST``,
``CCCI_IOC_SET_BOOT_DATA``, ``CCCI_IOC_SEND_BATTERY_INFO``,
``CCCI_IOC_SEND_ICUSB_NOTIFY``, ``CCCI_IOC_RELOAD_MD_TYPE``,
``CCCI_IOC_SET_EFUN``, ``CCCI_IOC_SET_CCIF_CG``,
``CCCI_IOC_DL_TRAFFIC_CONTROL``, ``CCCI_IOC_SET_MD_SBP_CFG``,
``CCCI_IOC_GET_MD_SBP_CFG``, ``CCCI_IOC_GET_CFG_SETTING``,
``CCCI_IOC_SEND_START_MD_REQUEST``, ``CCCI_IOC_SEND_STOP_MD_REQUEST``,
``CCCI_IOC_SEND_RUN_TIME_DATA``, ``CCCI_IOC_ALLOC_MD_LOG_MEM``
    Accepted and acknowledged. They carry baseband policy the kernel does
    not act on (the SIM slot is driven by the PMIC, the runtime data is
    part of the boot handshake), so they return success without writing
    hardware; an invalid payload size is rejected with ``EINVAL``.

IPC ioctls
----------

``CCCI_IPC_WAIT_MD_READY``
    Returns 0 when the modem is ready, ``EAGAIN`` otherwise.

``CCCI_IPC_RESET_RECV`` / ``CCCI_IPC_RESET_SEND``
    Drops the packets queued on the port.

``CCCI_IPC_UPDATE_TIME``, ``CCCI_IPC_WAIT_TIME_UPDATE``,
``CCCI_IPC_UPDATE_TIMEZONE``, ``CCCI_IPC_KERN_WRITE_TEST``
    Not implemented (``ENOTTY``).

Modem states and recovery
=========================

After ``CCCI_IOC_POWER_ON_MD`` the driver requests
``modem_1_wg_n.img`` (and the optional ``dsp_1_wg_n.bin``), programs the MD
boot vector, releases the MD from reset and starts the CLDMA rings. The
modem then has 20 seconds to send a valid
packet on the control (``CCCI_CONTROL_RX``) or system
(``CCCI_SYSTEM_RX``) channel; basebands that only fill the CCIF shared
SRAM are detected by the boot poller instead. Either event moves the modem
to ``CCCI_STATE_READY`` and brings the network carriers up.

A modem assert (bit 15 of ``seq_num``), an MD watchdog interrupt or a fatal
CLDMA bus error moves the modem to ``CCCI_STATE_EXCEPTION``: every port is
flushed (sequence numbers restart) and the firmware is reloaded. Losing the
handshake window or failing to load the image leaves the modem
``CCCI_STATE_GATED``.

Debugging
=========

``/sys/kernel/debug/ccci/md1/state`` reports the state, boot stage, boot
count, capability bits and the loaded firmware size, and accepts ``on``,
``off`` and ``reset`` writes to drive the life cycle by hand.
