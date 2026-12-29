// SPDX-License-Identifier: GPL-2.0-or-later
// Host copy of k27 0211's OSMetaClass.cpp helper and OSMetaClassBase::_ptmf2ptf, and the OSMemberFunctionCast macro of
// OSMetaClass.h. Build for arm64e with Apple clang (builtin path) and upstream clang (feature, no builtin); compare the
// virtual member function pointers of an override and call the resolved pointers. -DK27_OSMFC_UNPATCHED is the control.

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <ptrauth.h>

#ifndef HAS_APPLE_PAC
#define HAS_APPLE_PAC 1
#endif

enum {
	TAG_NONE,
	TAG_BASE,
	TAG_DERIVED,
	TAG_GRAND,
	TAG_DEEP,
	TAG_DEEPDERIVED,
	TAG_NONVIRT,
};
static volatile int g_tag;

struct OSMetaClassBase {
	typedef void (*_ptf_t)(void);

	virtual ~OSMetaClassBase() {}
	virtual void ping() { g_tag = TAG_BASE; }
	void nonvirt() { g_tag = TAG_NONVIRT; }

	static _ptf_t _ptmf2ptf(const OSMetaClassBase *self,
	    void (OSMetaClassBase::*func)(void));
};

#if __has_builtin(__builtin_load_member_function_pointer)
#define OSMemberFunctionCast(cptrtype, self, func)                       \
	((cptrtype) __builtin_load_member_function_pointer(*self, func) ? : \
	    (cptrtype) OSMetaClassBase::                                     \
		_ptmf2ptf(self, (void (OSMetaClassBase::*)(void)) func))
#else
#define OSMemberFunctionCast(cptrtype, self, func)         \
	(cptrtype) OSMetaClassBase::                       \
	    _ptmf2ptf(self, (void (OSMetaClassBase::*)(void)) func)
#endif

#if !defined(K27_OSMFC_UNPATCHED) && defined(HAS_APPLE_PAC) && \
        __has_feature(ptrauth_member_function_pointer_type_discrimination) && \
        !__has_builtin(__builtin_load_member_function_pointer)
static bool
ptmf_vfpthunk_slot(const uint32_t *insns, size_t *slot_off,
    uint16_t *vptr_disc, uint16_t *entity_hash)
{
	size_t i = 0;
	uint32_t addr_reg = 16;
	int64_t addr_off = 0;
	uint32_t base, rt;
	int64_t imm, off;
	bool preindex;
	bool slot[32] = {
		false
	};

	/* BTI c, as Apple's kernel flags (-mbranch-protection=bti) emit it. */
	if (insns[i] == 0xd503245fu) {
		i++;
	}
	/* ldr x16, [x0]; mov x17, x0; movk x17, #disc, lsl #48; autda x16, x17 */
	if (insns[i] != 0xf9400010u ||
	    insns[i + 1] != 0xaa0003f1u ||
	    (insns[i + 2] & 0xffe0001fu) != 0xf2e00011u ||
	    insns[i + 3] != 0xdac11a30u) {
		return false;
	}
	*vptr_disc = (uint16_t)((insns[i + 2] >> 5) & 0xffffu);
	i += 4;
	/* Upstream clang's pointer authentication check. */
	if (insns[i] == 0xaa1003f1u &&
	    insns[i + 1] == 0xdac147f1u &&
	    insns[i + 2] == 0xeb11021fu &&
	    insns[i + 3] == 0x54000040u &&
	    insns[i + 4] == 0xd4388e40u) {
		i += 5;
	}
	/* add/mov reg, x16, #off */
	if ((insns[i] & 0xff800000u) == 0x91000000u &&
	    ((insns[i] >> 5) & 31u) == 16u) {
		addr_reg = insns[i] & 31u;
		addr_off = (int64_t)((insns[i] >> 10) & 0xfffu) <<
		    (((insns[i] >> 22) & 1u) ? 12 : 0);
		i++;
	} else if ((insns[i] & 0xffe0ffe0u) == 0xaa0003e0u &&
	    ((insns[i] >> 16) & 31u) == 16u) {
		addr_reg = insns[i] & 31u;
		i++;
	} else if ((insns[i] & 0xff800000u) == 0x52800000u &&
	    (insns[i] & 0x00600000u) == 0) {
		/* mov wM, #off; add reg, x16, xM (offsets over an add immediate) */
		uint32_t imm_reg = insns[i] & 31u;
		uint32_t add = insns[i + 1];
		if ((add & 0xffe00000u) == 0x8b000000u &&
		    ((add >> 5) & 31u) == 16u &&
		    ((add >> 16) & 31u) == imm_reg &&
		    ((add >> 10) & 0x3fu) == 0) {
			addr_reg = add & 31u;
			addr_off = (int64_t)((insns[i] >> 5) & 0xffffu);
			i += 2;
		}
	}
	/* ldr rt, [base, #imm] or ldr rt, [base, #imm]! */
	if ((insns[i] & 0xffc00000u) == 0xf9400000u) {
		rt = insns[i] & 31u;
		base = (insns[i] >> 5) & 31u;
		imm = (int64_t)((insns[i] >> 10) & 0xfffu) * 8;
		preindex = false;
	} else if ((insns[i] & 0xffe00c00u) == 0xf8400c00u) {
		rt = insns[i] & 31u;
		base = (insns[i] >> 5) & 31u;
		imm = (int64_t)((insns[i] >> 12) & 0x1ffu);
		if (imm & 0x100) {
			imm -= 0x200;
		}
		preindex = true;
	} else {
		return false;
	}
	if (base != 16 && base != addr_reg) {
		return false;
	}
	off = (base == 16 ? 0 : addr_off) + imm;
	if (preindex) {
		slot[base] = true;
	}
	if (addr_off == off) {
		slot[addr_reg] = true;
	}
	if (off == 0) {
		slot[16] = true;
	}
	i++;
	/* mov xM, <slot address> */
	if ((insns[i] & 0xffe0ffe0u) == 0xaa0003e0u) {
		uint32_t rd = insns[i] & 31u;
		uint32_t rm = (insns[i] >> 16) & 31u;
		if (slot[rm]) {
			slot[rd] = true;
			i++;
		}
	}
	/* movk xM, #entity, lsl #48 */
	if ((insns[i] & 0xffe00000u) != 0xf2e00000u ||
	    !slot[insns[i] & 31u]) {
		return false;
	}
	*entity_hash = (uint16_t)((insns[i] >> 5) & 0xffffu);
	i++;
	/* braa rt, xM */
	if ((insns[i] & 0xfffff800u) != 0xd71f0800u ||
	    ((insns[i] >> 5) & 31u) != rt ||
	    !slot[insns[i] & 31u]) {
		return false;
	}
	*slot_off = (size_t)off;
	return true;
}
#endif

OSMetaClassBase::_ptf_t
#if defined(HAS_APPLE_PAC) && \
        __has_feature(ptrauth_member_function_pointer_type_discrimination) && \
        (defined(K27_OSMFC_UNPATCHED) || \
            __has_builtin(__builtin_load_member_function_pointer))
OSMetaClassBase::_ptmf2ptf(const OSMetaClassBase *self __attribute__((unused)),
    void (OSMetaClassBase::*func)(void))
#else
OSMetaClassBase::_ptmf2ptf(const OSMetaClassBase *self,
    void (OSMetaClassBase::*func)(void))
#endif
{
	struct ptmf_t {
		_ptf_t fPFN;
		ptrdiff_t delta;
	};
	union {
		void (OSMetaClassBase::*fIn)(void);
		struct ptmf_t pTMF;
	} map;
	_ptf_t pfn;

	map.fIn = func;
	pfn = map.pTMF.fPFN;

#if defined(HAS_APPLE_PAC) && \
	__has_feature(ptrauth_member_function_pointer_type_discrimination)
	if (pfn) {
		pfn = ptrauth_auth_and_resign(pfn, ptrauth_key_function_pointer,
		    ptrauth_type_discriminator(__typeof__(func)),
		    ptrauth_key_function_pointer,
		    ptrauth_function_pointer_type_discriminator(_ptf_t));
	}
#if !defined(K27_OSMFC_UNPATCHED) && !__has_builtin(__builtin_load_member_function_pointer)
	if (self && pfn) {
		const uint32_t *insns = (const uint32_t *)ptrauth_strip(
		    (const void *)pfn, ptrauth_key_function_pointer);
		size_t slot_off;
		uint16_t vptr_disc, entity_hash;
		if (ptmf_vfpthunk_slot(insns, &slot_off, &vptr_disc,
		    &entity_hash)) {
			const void *raw_vptr = *(const void *const *)self;
			const void *vtable = ptrauth_auth_data(raw_vptr,
			    ptrauth_key_cxx_vtable_pointer,
			    ptrauth_blend_discriminator(self, vptr_disc));
			const _ptf_t *vtentryp =
			    (const _ptf_t *)((uintptr_t)vtable + slot_off);
			uintptr_t auth_data =
			    ptrauth_blend_discriminator(vtentryp, entity_hash);
			pfn = ptrauth_auth_and_resign(*vtentryp,
			    ptrauth_key_function_pointer, auth_data,
			    ptrauth_key_function_pointer,
			    ptrauth_function_pointer_type_discriminator(_ptf_t));
		}
	}
#endif
	return pfn;
#else
	if (map.pTMF.delta & 1) {
		/* Not reached by the arm64e feature path this test builds. */
		return pfn;
	}
	return pfn;
#endif
}

struct Derived : OSMetaClassBase {
	void ping() override { g_tag = TAG_DERIVED; }
};

struct Grand : Derived {
	void ping() override { g_tag = TAG_GRAND; }
};

struct Plain : OSMetaClassBase {
};

#define DEEP_METHODS(X) \
	X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) \
	X(10) X(11) X(12) X(13) X(14) X(15) X(16) X(17) X(18) X(19) \
	X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) \
	X(30) X(31) X(32) X(33) X(34) X(35) X(36) X(37) X(38) X(39)

struct Deep : OSMetaClassBase {
#define DEEP_ONE(n) virtual void m##n() { g_tag = TAG_DEEP; }
	DEEP_METHODS(DEEP_ONE)
#undef DEEP_ONE
};

struct DeepDerived : Deep {
	void m39() override { g_tag = TAG_DEEPDERIVED; }
};

static bool
call_and_check(void (*pfn)(void), void *object, int want, bool deep)
{
	g_tag = TAG_NONE;
	if (deep) {
		((void (*)(Deep *))pfn)((Deep *)object);
	} else {
		((void (*)(OSMetaClassBase *))pfn)((OSMetaClassBase *)object);
	}
	return g_tag == want;
}

int
main()
{
	OSMetaClassBase base;
	Derived derived;
	Grand grand;
	Plain plain;
	Deep deep;
	DeepDerived deep_derived;

	void (*base_ping)(void) =
	    OSMemberFunctionCast(void (*)(void), &base, &OSMetaClassBase::ping);
	void (*derived_ping)(void) =
	    OSMemberFunctionCast(void (*)(void), &derived, &OSMetaClassBase::ping);
	void (*grand_ping)(void) =
	    OSMemberFunctionCast(void (*)(void), &grand, &OSMetaClassBase::ping);
	void (*plain_ping)(void) =
	    OSMemberFunctionCast(void (*)(void), &plain, &OSMetaClassBase::ping);
	void (*deep_m39)(void) =
	    OSMemberFunctionCast(void (*)(void), &deep, &Deep::m39);
	void (*deep_derived_m39)(void) =
	    OSMemberFunctionCast(void (*)(void), &deep_derived, &Deep::m39);
	void (*base_nonvirt)(void) =
	    OSMemberFunctionCast(void (*)(void), &base, &OSMetaClassBase::nonvirt);
	void (*derived_nonvirt)(void) =
	    OSMemberFunctionCast(void (*)(void), &derived, &OSMetaClassBase::nonvirt);

	bool calls = true;
	calls = call_and_check(base_ping, &base, TAG_BASE, false) && calls;
	calls = call_and_check(derived_ping, &derived, TAG_DERIVED, false) && calls;
	calls = call_and_check(grand_ping, &grand, TAG_GRAND, false) && calls;
	calls = call_and_check(plain_ping, &plain, TAG_BASE, false) && calls;
	calls = call_and_check(deep_m39, &deep, TAG_DEEP, true) && calls;
	calls = call_and_check(deep_derived_m39, &deep_derived, TAG_DEEPDERIVED, true) && calls;
	calls = call_and_check(base_nonvirt, &base, TAG_NONVIRT, false) && calls;
	calls = call_and_check(derived_nonvirt, &derived, TAG_NONVIRT, false) && calls;

	std::printf("feat=%d builtin=%d diff_bd=%d diff_dg=%d diff_bp=%d diff_dp=%d diff_deep=%d nonvirt_diff=%d calls=%d\n",
	    __has_feature(ptrauth_member_function_pointer_type_discrimination),
	    __has_builtin(__builtin_load_member_function_pointer),
	    base_ping != derived_ping,
	    derived_ping != grand_ping,
	    base_ping != plain_ping,
	    derived_ping != plain_ping,
	    deep_m39 != deep_derived_m39,
	    base_nonvirt != derived_nonvirt,
	    calls);
	return 0;
}
