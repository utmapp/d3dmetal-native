// Phase 5B. Each compiled entry contains exactly one operation under test.
// One thread group per dispatch. The independent marker stores flank the
// operation in lane 0. They do not indicate other lanes have finished.
RWByteAddressBuffer G : register(u1);
#if CASE == 7
RWStructuredBuffer<uint64_t> B : register(u2);
#elif CASE == 9 || CASE == 10
RWBuffer<uint64_t> T : register(u0);
#else
RWByteAddressBuffer B : register(u2);
#endif
#if CASE == 8
groupshared uint64_t sum;
#endif

[numthreads(64, 1, 1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (id.x == 0)
        G.Store(0, 0x12345678);

#if CASE == 3
    if (id.x == 0)
        B.Store2(0, uint2(0x55667788, 0x11223344));
#elif CASE == 4
    // Read the 0x400 seed at runtime and carry across the low 32 bits.
    if (id.x == 0)
        B.Store<uint64_t>(0, B.Load<uint64_t>(0) + 0x3ffffffc40ull);
#elif CASE == 5
    B.InterlockedAdd(0, 1u);
#elif CASE == 6
    B.InterlockedAdd64(0, 0x100000001ull);
#elif CASE == 7
    InterlockedAdd(B[0], 0x100000001ull);
#elif CASE == 8
    if (id.x == 0)
        sum = 0;
    GroupMemoryBarrierWithGroupSync();
    InterlockedAdd(sum, 0x100000001ull);
    GroupMemoryBarrierWithGroupSync();
    if (id.x == 0)
        B.Store<uint64_t>(0, sum);
#elif CASE == 9
    InterlockedAdd(T[0], 0x100000001ull);
#elif CASE == 10
    InterlockedMax(T[1], (uint64_t)(id.x + 1) << 33);
#else
#error select CASE 3 through 10
#endif

    if (id.x == 0)
        G.Store(4, 0x9abcdef0);
}
