#pragma once
// Optional OpenCL 1.2 ICD. Keep the CPU build independent of vendor SDKs.
#ifdef _WIN32
#define CLAPI __stdcall
#else
#include <dlfcn.h>
#define CLAPI
#endif
using Id = void *;
using U = uint32_t;
using Flags = uint64_t;
struct Device {
    Id id;
    std::string name;
};
struct OpenCL {
    Id lib = nullptr, ctx = nullptr, queue = nullptr, program = nullptr, kernel = nullptr, buf[4]{};
    std::vector<Device> devices;
#define CLF(T, F, ...) T(CLAPI *F)(__VA_ARGS__) = nullptr
    CLF(int, clGetPlatformIDs, U, Id *, U *);
    CLF(int, clGetDeviceIDs, Id, Flags, U, Id *, U *);
    CLF(int, clGetDeviceInfo, Id, U, size_t, void *, size_t *);
    CLF(Id, clCreateContext, const intptr_t *, U, const Id *,
        void(CLAPI *)(const char *, const void *, size_t, void *), void *, int *);
    CLF(Id, clCreateCommandQueue, Id, Id, Flags, int *);
    CLF(Id, clCreateProgramWithSource, Id, U, const char **, const size_t *, int *);
    CLF(int, clBuildProgram, Id, U, const Id *, const char *, void(CLAPI *)(Id, void *), void *);
    CLF(Id, clCreateKernel, Id, const char *, int *);
    CLF(Id, clCreateBuffer, Id, Flags, size_t, void *, int *);
    CLF(int, clSetKernelArg, Id, U, size_t, const void *);
    CLF(int, clEnqueueNDRangeKernel, Id, Id, U, const size_t *, const size_t *, const size_t *, U,
        const Id *, Id *);
    CLF(int, clEnqueueWriteBuffer, Id, Id, U, size_t, size_t, const void *, U, const Id *, Id *);
    CLF(int, clEnqueueReadBuffer, Id, Id, U, size_t, size_t, void *, U, const Id *, Id *);
    CLF(int, clReleaseMemObject, Id);
    CLF(int, clReleaseKernel, Id);
    CLF(int, clReleaseProgram, Id);
    CLF(int, clReleaseCommandQueue, Id);
    CLF(int, clReleaseContext, Id);
#undef CLF
    int active = -1;
    void enumerate() {
#ifdef _WIN32
        lib = LoadLibraryExW(L"OpenCL.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
#define SYM(F)                                                                                             \
    F = reinterpret_cast<decltype(F)>(GetProcAddress((HMODULE)lib, #F));                                   \
    if (!F)                                                                                                \
    return
#else
        lib = dlopen("libOpenCL.so.1", RTLD_NOW | RTLD_LOCAL);
        if (!lib)
            lib = dlopen("libOpenCL.so", RTLD_NOW | RTLD_LOCAL);
#define SYM(F)                                                                                             \
    F = reinterpret_cast<decltype(F)>(dlsym(lib, #F));                                                     \
    if (!F)                                                                                                \
    return
#endif
        if (!lib)
            return;
        SYM(clGetPlatformIDs);
        SYM(clGetDeviceIDs);
        SYM(clGetDeviceInfo);
        SYM(clCreateContext);
        SYM(clCreateCommandQueue);
        SYM(clCreateProgramWithSource);
        SYM(clBuildProgram);
        SYM(clCreateKernel);
        SYM(clCreateBuffer);
        SYM(clSetKernelArg);
        SYM(clEnqueueNDRangeKernel);
        SYM(clEnqueueWriteBuffer);
        SYM(clEnqueueReadBuffer);
        SYM(clReleaseMemObject);
        SYM(clReleaseKernel);
        SYM(clReleaseProgram);
        SYM(clReleaseCommandQueue);
        SYM(clReleaseContext);
#undef SYM
        Id ps[64], ds[64];
        U np = 0, nd = 0;
        if (clGetPlatformIDs(64, ps, &np))
            return;
        for (U p = 0; p < std::min(np, 64u); p++) {
            if (clGetDeviceIDs(ps[p], 4, 64, ds, &nd))
                continue;
            for (U i = 0; i < std::min(nd, 64u); i++) {
                char name[512] = {};
                U available = 0;
                if (!clGetDeviceInfo(ds[i], 0x1027, sizeof(available), &available, nullptr) && available &&
                    !clGetDeviceInfo(ds[i], 0x102B, 511, name, nullptr))
                    devices.push_back({ds[i], name});
            }
        }
    }
    void reset() {
        for (Id &b : buf) {
            if (b)
                clReleaseMemObject(b);
            b = nullptr;
        }
        if (kernel)
            clReleaseKernel(kernel);
        if (program)
            clReleaseProgram(program);
        if (queue)
            clReleaseCommandQueue(queue);
        if (ctx)
            clReleaseContext(ctx);
        kernel = program = queue = ctx = nullptr;
        active = -1;
    }
    ~OpenCL() {
        reset();
        if (lib) {
#ifdef _WIN32
            FreeLibrary((HMODULE)lib);
#else
            dlclose(lib);
#endif
        }
    }
    static constexpr U cap = 65536;
    bool init(int idx) {
        if (idx < 0 || size_t(idx) >= devices.size())
            return false;
        if (active == idx)
            return true;
        reset();
        // Partition masks define concatenation. Each remaining boundary consumes
        // two bits. Fold the current multiplicative term before summing fractions.
        const char *src = R"CL(
 __kernel void scan(__global const uchar* d,__global const uint* masks,
 __global uint* count,__global uint* hits,uint n,uint shift,uint base){
 uint ix=base+(uint)get_global_id(0), mask=masks[ix>>shift], code=ix;
 long a=0,b=1,p=0,q=1,x=d[0];
 uint op=0;
 for(uint i=1;i<=n;i++){
   if(i<n && !(mask & (1u<<(i-1)))) { x=x*10+d[i];continue; }
   if(op<2){a=a*q+p*b;b*=q;p=op?-x:x;q=1;}
   else if(op==2)p*=x;
   else {if(x==0)return;q*=x;}
   if(i==n)break;
   x=d[i];op=code&3u;code>>=2;
 }
 if(a*q+p*b==67L*b*q){
    uint pos=atomic_inc(count);
    if(pos<65536)hits[pos]=ix;
 }
 })CL";
        Id dev = devices[idx].id;
        int e = 0;
        if (!(ctx = clCreateContext(nullptr, 1, &dev, nullptr, nullptr, &e)))
            return false;
        if (!(queue = clCreateCommandQueue(ctx, dev, 0, &e)))
            return false;
        if (!(program = clCreateProgramWithSource(ctx, 1, &src, nullptr, &e)))
            return false;
        if (clBuildProgram(program, 1, &dev, nullptr, nullptr, nullptr))
            return false;
        if (!(kernel = clCreateKernel(program, "scan", &e)))
            return false;
        size_t sizes[] = {16, 4096 * 4, 4, cap * 4};
        for (int i = 0; i < 4; i++) {
            buf[i] = clCreateBuffer(ctx, 1, sizes[i], nullptr, &e);
            if (!buf[i] || clSetKernelArg(kernel, i, sizeof(Id), &buf[i]))
                return false;
        }
        active = idx;
        return true;
    }
    bool scan(const std::string &s, U cost, std::vector<std::string> &out, std::atomic<bool> &stop,
              uint64_t &tested) {
        U n = s.size(), shift = cost * 2;
        if (cost >= n)
            return true;
        unsigned char d[16] = {};
        for (U i = 0; i < n; i++)
            d[i] = s[i] - '0';
        std::vector<U> m;
        for (U j = 0; j < (1u << (n - 1)); j++)
            if (U(__builtin_popcount(j)) == cost)
                m.push_back(j);
        auto write = [&](int i, size_t len, const void *data) {
            return clEnqueueWriteBuffer(queue, buf[i], 1, 0, len, data, 0, nullptr, nullptr);
        };
        auto read = [&](int i, size_t len, void *data) {
            return clEnqueueReadBuffer(queue, buf[i], 1, 0, len, data, 0, nullptr, nullptr);
        };
        if (write(0, n, d) || write(1, m.size() * 4, m.data()) || clSetKernelArg(kernel, 4, 4, &n) ||
            clSetKernelArg(kernel, 5, 4, &shift))
            return false;
        U total = U(m.size()) << shift;
        for (U base = 0; base < total && !stop; base += 1048576) {
            size_t sz = std::min(1048576u, total - base);
            U cnt = 0;
            if (write(2, 4, &cnt) || clSetKernelArg(kernel, 6, 4, &base) ||
                clEnqueueNDRangeKernel(queue, kernel, 1, nullptr, &sz, nullptr, 0, nullptr, nullptr) ||
                read(2, 4, &cnt))
                return false;
            tested += sz;
            if (!cnt)
                continue;
            std::vector<U> hits(std::min(cnt, cap));
            if (read(3, hits.size() * 4, hits.data()))
                return false;
            for (U ix : hits) {
                U mask = m[ix >> shift];
                std::string f;
                for (U i = 0; i < n; i++) {
                    f += s[i];
                    if ((mask >> i) & 1u) {
                        f += "+-*/"[ix & 3u];
                        ix >>= 2;
                    }
                }
                out.push_back(f);
                if (out.size() >= 24000)
                    return true;
            }
        }
        return true;
    }
};
