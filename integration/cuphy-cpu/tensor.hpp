/* SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <cuphy.h>
#include <initializer_list>

bool cpu_tensor(const cuphyTensorPrm_t &tensor, cuphyDataType_t type, std::initializer_list<int> dimensions);

bool cpu_iq_tensor(const cuphyTensorPrm_t &tensor, cuphyDataType_t type,
                   unsigned subcarriers, unsigned symbols, unsigned antennas);
