#include <stdio.h>
#include <stddef.h>
#include <cuda.h>
int main(void)
{
    printf("sizeof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC)=%zu\n", sizeof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC));
    printf("type@%zu handle@%zu name@%zu size@%zu flags@%zu\n",
           offsetof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC, type),
           offsetof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC, handle),
           offsetof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC, name),
           offsetof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC, size),
           offsetof(CUDA_EXTERNAL_MEMORY_HANDLE_DESC, flags));
    printf("OPAQUE_WIN32=%d KMT=%d D3D11=%d D3D11KMT=%d D3D12_HEAP=%d D3D12_RES=%d\n",
           (int)CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32,
           (int)CU_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_KMT,
           (int)CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE,
           (int)CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_KMT,
           (int)CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_HEAP,
           (int)CU_EXTERNAL_MEMORY_HANDLE_TYPE_D3D12_RESOURCE);
    printf("sizeof(CUDA_EXTERNAL_MEMORY_BUFFER_DESC)=%zu off@%zu size@%zu flags@%zu\n",
           sizeof(CUDA_EXTERNAL_MEMORY_BUFFER_DESC),
           offsetof(CUDA_EXTERNAL_MEMORY_BUFFER_DESC, offset),
           offsetof(CUDA_EXTERNAL_MEMORY_BUFFER_DESC, size),
           offsetof(CUDA_EXTERNAL_MEMORY_BUFFER_DESC, flags));
    return 0;
}
