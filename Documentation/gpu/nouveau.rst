.. SPDX-License-Identifier: (GPL-2.0+ OR MIT)

===============================
 drm/nouveau NVIDIA GPU Driver
===============================

The drm/nouveau driver provides support for a wide range of NVIDIA GPUs,
covering GeForce, Quadro, and Tesla series, from the NV04 architecture up
to the latest Turing, Ampere, Ada families.

NVKM: NVIDIA Kernel Manager
===========================

The NVKM component serves as the core abstraction layer within the nouveau
driver, responsible for managing NVIDIA GPU hardware at the kernel level.
NVKM provides a unified interface for handling various GPU  architectures.

It enables resource management, power control, memory handling, and command
submission required for the proper functioning of NVIDIA GPUs under the
nouveau driver.

NVKM plays a critical role in abstracting hardware complexities and
providing a consistent API to upper layers of the driver stack.

GSP Support
------------------------

.. kernel-doc:: drivers/gpu/drm/nouveau/nvkm/subdev/gsp/rm/r535/rpc.c
   :doc: GSP message queue element

.. kernel-doc:: drivers/gpu/drm/nouveau/include/nvkm/subdev/gsp.h
   :doc: GSP message handling policy

SVM migrate on fault
--------------------

With the experimental shared virtual memory support
(``CONFIG_DRM_NOUVEAU_SVM``), the ``nouveau.svm_migrate_on_fault`` module
parameter (default off) selects a lazy migration policy: system memory is
migrated to VRAM when the GPU faults on it, in the same page table walk
that resolves the fault. ``SVM_BIND`` then doesn't migrate the bound range
up front, and pages the GPU already maps in system memory stay there until
they fault again. A page that can't be migrated is mapped in place. The
parameter can be changed at runtime; each process uses the value it had
when the process set up SVM on the device.
