/* cuda_dmin.cu - GPU-accelerated d_min certification for cyclic codes.
 *
 * Certifies d_min >= 2t+1 for a cyclic (CRC-style) code by checking that
 * all error patterns of weight <= t have distinct nonzero syndromes.
 * One thread block per candidate polynomial; 256 threads cooperate.
 * Syndromes live in a per-block epoch-tagged hash table in global memory
 * (no clearing between candidates: epoch = candidate iteration + 1).
 * Pattern enumeration: weight-1 singles, weight-2 pairs, weight-3
 * triples (outer (i,j) pair per thread, inner k loop). t=2 or t=3.
 *
 * Host modes:
 *   sweep n r t ncand seed [outfile]  GPU sweep, survivors to outfile
 *   cpu   n r t ncand seed             CPU reference (sort-based), timing
 *   xcheck n r t ncand seed            GPU vs CPU bit-for-bit agreement
 *   cpucheck n r t polyfile            sort-based certify of listed polys
 * A candidate "passes" iff all weight<=t syndromes are distinct & nonzero.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <cuda_runtime.h>

#define LOGT 21
#define TSIZE (1u << LOGT)
#define TMASK (TSIZE - 1)

static uint64_t rng_s;
static void rng_seed(uint64_t s){ rng_s = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next(void){
    uint64_t x = rng_s; x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng_s = x; return x * 0x2545F4914F6CDD1DULL;
}
static double now_sec(void){
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* host poly_mod (also used by CPU path) */
static uint32_t poly_mod_h(uint64_t v, int deg_v, uint64_t g, int r){
    for(int i = deg_v - 1; i >= r; i--)
        if((v >> i) & 1ULL) v ^= (g << (i - r));
    return (uint32_t)(v & ((r >= 64) ? ~0ULL : ((1ULL << r) - 1)));
}
static void single_syn_h(uint64_t g, int r, int n, uint32_t *s){
    /* x^m mod g by linear recurrency: x^r == glow (mod g).
     * The old (1ULL<<j)<<r form overflows for j+r >= 64 (n > 64). */
    uint32_t mask = (r >= 32) ? 0xFFFFFFFFu : ((1u << r) - 1);
    uint32_t glow = (uint32_t)(g & mask);
    uint32_t pw[128];
    uint32_t rem = 1; /* x^0 */
    pw[0] = 1;
    for(int m = 1; m < n; m++){
        int top = (rem >> (r - 1)) & 1u;
        rem = (uint32_t)((rem << 1) & mask);
        if(top) rem ^= glow;
        pw[m] = rem;
    }
    for(int i = 0; i < n; i++)
        s[i] = (i < r) ? (1u << i) : pw[i];
}

/* ---------------- device ---------------- */
__device__ static uint32_t poly_mod_d(uint64_t v, int deg_v, uint64_t g, int r){
    for(int i = deg_v - 1; i >= r; i--)
        if((v >> i) & 1ULL) v ^= (g << (i - r));
    return (uint32_t)(v & ((r >= 64) ? ~0ULL : ((1ULL << r) - 1)));
}

/* Insert syndrome v into this block's epoch-tagged table.
 * Returns 1 if v was already present (duplicate), 0 if inserted.
 * v != 0 is required. fail flag set by caller on duplicate. */
__device__ static __forceinline__ int table_insert(uint64_t *table, uint32_t v, uint32_t ep){
    uint32_t h = (v * 2654435761u) >> (32 - LOGT);
    uint64_t want = ((uint64_t)ep << 32) | v;
    while(true){
        uint64_t cur = table[h];
        uint32_t cur_ep = (uint32_t)(cur >> 32);
        if(cur_ep != ep){
            uint64_t old = atomicCAS((unsigned long long *)&table[h],
                                     (unsigned long long)cur,
                                     (unsigned long long)want);
            if(old == cur) return 0;
            cur = old;
            cur_ep = (uint32_t)(cur >> 32);
            if(cur_ep != ep) continue;
        }
        if((uint32_t)cur == v) return 1; /* duplicate */
        h = (h + 1) & TMASK;
    }
}

__global__ void certify_kernel(const uint64_t *polys, uint8_t *pass, int ncand,
                               int n, int r, int tlevel, uint64_t *pool){
    __shared__ uint32_t s[128];
    __shared__ uint32_t pw[128];
    __shared__ int fail;
    __shared__ uint32_t ep;
    int tid = threadIdx.x;
    int nthreads = blockDim.x;
    int bid = blockIdx.x;
    uint64_t *table = pool + (size_t)bid * TSIZE;
    for(int c = bid, it = 0; c < ncand; c += gridDim.x, it++){
        if(tid == 0){ fail = 0; ep = (uint32_t)(it + 1); }
        uint64_t g = polys[c];
        if(tid == 0){
            uint32_t mask = (r >= 32) ? 0xFFFFFFFFu : ((1u << r) - 1);
            uint32_t glow = (uint32_t)(g & mask);
            uint32_t rem = 1;
            pw[0] = 1;
            for(int m = 1; m < n; m++){
                int top = (rem >> (r - 1)) & 1u;
                rem = (uint32_t)((rem << 1) & mask);
                if(top) rem ^= glow;
                pw[m] = rem;
            }
        }
        __syncthreads();
        for(int i = tid; i < n; i += nthreads)
            s[i] = (i < r) ? (1u << i) : pw[i];
        __syncthreads();
        uint32_t myep = ep;
        /* weight 1 */
        for(int i = tid; i < n && !fail; i += nthreads){
            uint32_t v = s[i];
            if(v == 0 || table_insert(table, v, myep)) atomicExch(&fail, 1);
        }
        __syncthreads();
        if(fail){ __syncthreads(); continue; }
        /* pair count C(n,2); thread's slice decoded to (i,j) */
        long npair = (long)n * (n - 1) / 2;
        for(long q = tid; q < npair && !fail; q += nthreads){
            /* decode q -> (i,j), i<j */
            long qq = q; int i = 0;
            while(qq >= (n - 1 - i)){ qq -= (n - 1 - i); i++; }
            int j = i + 1 + (int)qq;
            uint32_t v = s[i] ^ s[j];
            if(v == 0 || table_insert(table, v, myep)) atomicExch(&fail, 1);
            if(tlevel >= 3){
                /* triples (i,j,k), k>j */
                for(int k = j + 1; k < n && !fail; k++){
                    uint32_t v3 = v ^ s[k];
                    if(v3 == 0 || table_insert(table, v3, myep)){ atomicExch(&fail, 1); break; }
                }
            }
        }
        __syncthreads();
        if(tid == 0) pass[c] = fail ? 0 : 1;
        __syncthreads();
    }
}

/* ---------------- CPU reference (sort-based) ---------------- */
static int cmp_u32(const void *a, const void *b){
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}
/* certify one poly on CPU: 1 pass (dmin >= 2t+1), 0 fail. t = 2, 3 or 4. */
static int cpu_certify(uint64_t g, int n, int r, int t){
    uint32_t s[128];
    single_syn_h(g, r, n, s);
    size_t cap = (size_t)n + (size_t)n * (n - 1) / 2;
    if(t >= 3) cap += (size_t)n * (n - 1) * (n - 2) / 6;
    if(t >= 4) cap += (size_t)n * (n - 1) * (n - 2) * (n - 3) / 24;
    uint32_t *arr = (uint32_t *)malloc(cap * sizeof *arr);
    size_t m = 0;
    for(int i = 0; i < n; i++){
        if(s[i] == 0){ free(arr); return 0; }
        arr[m++] = s[i];
    }
    for(int i = 0; i < n; i++)
        for(int j = i + 1; j < n; j++){
            uint32_t v = s[i] ^ s[j];
            if(v == 0){ free(arr); return 0; }
            arr[m++] = v;
        }
    if(t >= 3)
        for(int i = 0; i < n; i++)
            for(int j = i + 1; j < n; j++)
                for(int k = j + 1; k < n; k++){
                    uint32_t v = s[i] ^ s[j] ^ s[k];
                    if(v == 0){ free(arr); return 0; }
                    arr[m++] = v;
                }
    if(t >= 4)
        for(int i = 0; i < n; i++)
            for(int j = i + 1; j < n; j++)
                for(int k = j + 1; k < n; k++)
                    for(int l = k + 1; l < n; l++){
                        uint32_t v = s[i] ^ s[j] ^ s[k] ^ s[l];
                        if(v == 0){ free(arr); return 0; }
                        arr[m++] = v;
                    }
    qsort(arr, m, sizeof *arr, cmp_u32);
    int ok = 1;
    for(size_t i = 1; i < m; i++) if(arr[i] == arr[i - 1]){ ok = 0; break; }
    free(arr);
    return ok;
}

static uint64_t rand_poly(int r){
    uint64_t low;
    do { low = rng_next() & ((r >= 64) ? ~0ULL : ((1ULL << r) - 1)); }
    while((low & 1ULL) == 0);
    return (1ULL << r) | low;
}

#define CUDA_CHECK(x) do{ cudaError_t e = (x); if(e != cudaSuccess){ \
    fprintf(stderr, "CUDA %s at %s:%d\n", cudaGetErrorString(e), __FILE__, __LINE__); return 1; } }while(0)

int main(int argc, char **argv){
    if(argc < 2){
        fprintf(stderr, "usage: cuda_dmin sweep|cpu|xcheck|cpucheck n r t ...\n");
        return 1;
    }
    const char *mode = argv[1];
    if(!strcmp(mode, "cpucheck")){
        if(argc < 6){ fprintf(stderr, "cpucheck n r t polyfile\n"); return 1; }
        int n = atoi(argv[2]), r = atoi(argv[3]), t = atoi(argv[4]);
        FILE *f = fopen(argv[5], "r");
        if(!f){ perror("polyfile"); return 1; }
        char line[128];
        while(fgets(line, sizeof line, f)){
            uint64_t g = strtoull(line, NULL, 0);
            if(!g) continue;
            printf("0x%llx %s\n", (unsigned long long)g,
                   cpu_certify(g, n, r, t) ? "PASS" : "FAIL");
        }
        fclose(f);
        return 0;
    }
    if(argc < 7){ fprintf(stderr, "usage: cuda_dmin sweep|cpu|xcheck n r t ncand seed [outfile]\n"); return 1; }
    int n = atoi(argv[2]), r = atoi(argv[3]), t = atoi(argv[4]);
    int ncand = atoi(argv[5]);
    uint64_t seed = strtoull(argv[6], NULL, 0);
    if(n < 8 || n > 128 || r < 4 || r > 32 || (t != 2 && t != 3 && t != 4) || ncand <= 0){
        fprintf(stderr, "bad params (n 8..128, r 4..32, t 2|3|4)\n");
        return 1;
    }
    if(t == 4 && strcmp(mode, "cpu") && strcmp(mode, "cpucheck")){ fprintf(stderr, "t=4 is CPU-only (cpu/cpucheck modes)\n"); return 1; }
    rng_seed(seed);
    uint64_t *polys = (uint64_t *)malloc((size_t)ncand * sizeof *polys);
    for(int i = 0; i < ncand; i++) polys[i] = rand_poly(r);
    printf("# cuda_dmin mode=%s n=%d r=%d t=%d (dmin>=%d) ncand=%d seed=0x%llx\n",
           mode, n, r, t, 2 * t + 1, ncand, (unsigned long long)seed);
    fflush(stdout);
    if(!strcmp(mode, "cpu")){
        double t0 = now_sec();
        int npass = 0;
        for(int i = 0; i < ncand; i++) npass += cpu_certify(polys[i], n, r, t);
        double dt = now_sec() - t0;
        printf("CPU ncand=%d pass=%d (%.3f%%) secs=%.2f cands_per_sec=%.1f\n",
               ncand, npass, 100.0 * npass / ncand, dt, ncand / dt);
        return 0;
    }
    /* GPU path */
    int dev = 0;
    cudaDeviceProp prop;
    CUDA_CHECK(cudaGetDeviceProperties(&prop, dev));
    printf("# gpu: %s %d SMs, %zu MB\n", prop.name, prop.multiProcessorCount,
           prop.totalGlobalMem >> 20);
    uint64_t *d_polys; uint8_t *d_pass;
    CUDA_CHECK(cudaMalloc(&d_polys, (size_t)ncand * sizeof *d_polys));
    CUDA_CHECK(cudaMalloc(&d_pass, (size_t)ncand));
    CUDA_CHECK(cudaMemcpy(d_polys, polys, (size_t)ncand * sizeof *d_polys, cudaMemcpyHostToDevice));
    int nblocks = 128;
    size_t pool_bytes = (size_t)nblocks * TSIZE * sizeof(uint64_t);
    uint64_t *pool;
    CUDA_CHECK(cudaMalloc(&pool, pool_bytes));
    CUDA_CHECK(cudaMemset(pool, 0, pool_bytes));
    printf("# pool: %d blocks x 2^%d slots = %.2f GB\n", nblocks, LOGT, pool_bytes / 1e9);
    fflush(stdout);
    cudaEvent_t ev0, ev1;
    cudaEventCreate(&ev0); cudaEventCreate(&ev1);
    cudaEventRecord(ev0);
    certify_kernel<<<nblocks, 256>>>(d_polys, d_pass, ncand, n, r, t, pool);
    CUDA_CHECK(cudaGetLastError());
    CUDA_CHECK(cudaDeviceSynchronize());
    cudaEventRecord(ev1);
    cudaEventSynchronize(ev1);
    float ms = 0; cudaEventElapsedTime(&ms, ev0, ev1);
    uint8_t *pass = (uint8_t *)malloc(ncand);
    CUDA_CHECK(cudaMemcpy(pass, d_pass, ncand, cudaMemcpyDeviceToHost));
    int npass = 0;
    for(int i = 0; i < ncand; i++) npass += pass[i];
    printf("GPU ncand=%d pass=%d (%.4f%%) secs=%.3f cands_per_sec=%.1f\n",
           ncand, npass, 100.0 * npass / ncand, ms / 1000.0, ncand / (ms / 1000.0));
    if(!strcmp(mode, "xcheck")){
        double t0 = now_sec();
        int bad = 0;
        for(int i = 0; i < ncand; i++){
            int c = cpu_certify(polys[i], n, r, t);
            if(c != pass[i]){
                if(bad < 5) printf("MISMATCH i=%d poly=0x%llx gpu=%d cpu=%d\n",
                                   i, (unsigned long long)polys[i], pass[i], c);
                bad++;
            }
        }
        printf("XCHECK ncand=%d mismatches=%d cpu_secs=%.2f\n", ncand, bad, now_sec() - t0);
        return bad ? 1 : 0;
    }
    if(argc > 7){
        FILE *f = fopen(argv[7], "w");
        if(!f){ perror("outfile"); return 1; }
        for(int i = 0; i < ncand; i++)
            if(pass[i]) fprintf(f, "0x%llx\n", (unsigned long long)polys[i]);
        fclose(f);
        printf("# survivors written to %s\n", argv[7]);
    } else {
        int shown = 0;
        for(int i = 0; i < ncand && shown < 20; i++)
            if(pass[i]){ printf("SURVIVOR 0x%llx\n", (unsigned long long)polys[i]); shown++; }
    }
    return 0;
}
