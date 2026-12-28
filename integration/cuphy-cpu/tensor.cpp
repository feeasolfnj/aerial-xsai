/* SPDX-License-Identifier: Apache-2.0 */
#include "tensor.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <new>

struct cuphyTensorDescriptor {
    cuphyDataType_t type{};
    std::array<int, 3> dimensions{};
    int rank = 0;
    bool initialized = false;
};

cuphyStatus_t CUPHYWINAPI cuphyCreateTensorDescriptor(cuphyTensorDescriptor_t *descriptor)
{
    if (!descriptor)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    *descriptor = new (std::nothrow) cuphyTensorDescriptor;
    return *descriptor ? CUPHY_STATUS_SUCCESS : CUPHY_STATUS_ALLOC_FAILED;
}

cuphyStatus_t CUPHYWINAPI cuphySetTensorDescriptor(cuphyTensorDescriptor_t descriptor,
                                                 cuphyDataType_t type, int rank,
                                                 const int dims[], const int strides[],
                                                 unsigned flags)
{
    if (!descriptor)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    descriptor->initialized = false;
    if (!dims)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    if (type != CUPHY_C_16F && type != CUPHY_C_32F && type != CUPHY_R_32F && type != CUPHY_R_32U)
        return CUPHY_STATUS_UNSUPPORTED_TYPE;
    if (rank < 1 || rank > 3)
        return CUPHY_STATUS_UNSUPPORTED_RANK;
    if (flags)
        return CUPHY_STATUS_UNSUPPORTED_LAYOUT;
    int stride = 1;
    for (int i = 0; i < rank; ++i) {
        if (dims[i] <= 0 || (strides && strides[i] != stride)
            || (i + 1 < rank && stride > std::numeric_limits<int>::max() / dims[i]))
            return CUPHY_STATUS_UNSUPPORTED_LAYOUT;
        if (i + 1 < rank)
            stride *= dims[i];
    }
    descriptor->rank = rank;
    descriptor->type = type;
    std::copy_n(dims, rank, descriptor->dimensions.begin());
    descriptor->initialized = true;
    return CUPHY_STATUS_SUCCESS;
}

cuphyStatus_t CUPHYWINAPI cuphyDestroyTensorDescriptor(cuphyTensorDescriptor_t descriptor)
{
    if (!descriptor)
        return CUPHY_STATUS_INVALID_ARGUMENT;
    delete descriptor;
    return CUPHY_STATUS_SUCCESS;
}

bool cpu_tensor(const cuphyTensorPrm_t &tensor, cuphyDataType_t type, std::initializer_list<int> dimensions)
{
    const auto *d = tensor.desc;
    return tensor.pAddr && d && d->initialized && d->type == type
           && d->rank == int(dimensions.size()) && std::equal(dimensions.begin(), dimensions.end(), d->dimensions.begin());
}

bool cpu_iq_tensor(const cuphyTensorPrm_t &tensor, cuphyDataType_t type,
                   unsigned subcarriers, unsigned symbols, unsigned antennas)
{
    return cpu_tensor(tensor, type, {int(subcarriers), int(symbols), int(antennas)});
}
