// SPDX-License-Identifier: GPL-2.0-only
/*
 * tegra_gbm.so: the GBM backend Mesa's libgbm loads for the "tegra" DRM
 * driver, or with GBM_BACKEND=tegra, from GBM_BACKENDS_PATH. The backend
 * itself is in libnvwsi.so (gbm.c), which shares its buffers with EGL
 * windows.
 */

#include "gbm_backend_abi.h"

const struct gbm_backend *nvwsi_gbm_get_backend(const struct gbm_core *core);

__attribute__((visibility("default")))
const struct gbm_backend *GBM_GET_BACKEND_PROC(const struct gbm_core *core)
{
	return nvwsi_gbm_get_backend(core);
}
