// A small x64 instruction decoder, enough for compiler-made code: each
// instruction's length, opcode, ModRM operands, memory operand (base, index,
// displacement, RIP-relative target) and immediate. Jef's lookups in ZBrush's
// code (ZbNative.h) match what instructions do (load this global, then a
// float from [that register + o]), not their bytes, so a ZBrush built with
// AVX instead of SSE (2027: vmovss for movss), or with other registers, still
// matches. Reads only; never runs anything.
#pragma once
#include <cstdint>
#include <cstring>

namespace zbn {

struct Insn {
	uintptr_t at = 0;
	int len = 0;          // 0: not decoded
	int map = 0;          // 0 one-byte, 1 0F, 2 0F38, 3 0F3A
	uint8_t op = 0;
	bool modrm = false, vex = false, w = false;
	int pfx = 0;          // 0 none, 1 66, 2 F3, 3 F2 (legacy or VEX.pp)
	int mod = 0, reg = 0, rm = 0;  // reg and rm with REX/VEX extension
	int base = -1, index = -1;     // memory operand: -1 none, 16 RIP
	int scale = 1;                 // the index's multiplier (1, 2, 4, 8)
	int32_t disp = 0;
	int64_t imm = 0;
	bool Mem() const { return modrm && mod != 3; }
	uintptr_t Rip() const { return at + len + static_cast<intptr_t>(disp); }  // base 16
	uintptr_t Next() const { return at + len; }
	// mov r64,[mem] (8B with REX.W)
	bool LoadQ() const { return map == 0 && op == 0x8B && w && Mem(); }
	// mov r32,[mem]
	bool LoadD() const { return map == 0 && op == 0x8B && !w && pfx != 1 && Mem(); }
	// lea r,[mem]
	bool Lea() const { return map == 0 && op == 0x8D && Mem(); }
	// mov [mem],r64
	bool StoreQ() const { return map == 0 && op == 0x89 && w && Mem(); }
	// mov [mem],r32
	bool StoreD() const { return map == 0 && op == 0x89 && !w && pfx != 1 && Mem(); }
	// movss/vmovss xmm,[mem] (scalar float load, SSE or AVX)
	bool LoadSS() const { return map == 1 && op == 0x10 && pfx == 2 && Mem(); }
	bool StoreSS() const { return map == 1 && op == 0x11 && pfx == 2 && Mem(); }
	// call rel32 / jmp rel32
	bool Call() const { return map == 0 && op == 0xE8; }
	uintptr_t Target() const { return at + len + static_cast<intptr_t>(imm); }
	// call [mem] (FF /2)
	bool CallMem() const { return map == 0 && op == 0xFF && modrm && (reg & 7) == 2 && Mem(); }
	bool Ret() const { return map == 0 && (op == 0xC3 || op == 0xC2); }
};

// Decodes the instruction at p (len 0 if it can't).
inline Insn Decode(uintptr_t p)
{
	Insn d;
	d.at = p;
	const uint8_t* b = reinterpret_cast<const uint8_t*>(p);
	int i = 0, rex = 0;
	bool opsize = false, adsize = false;
	for (;; ++i) {
		const uint8_t c = b[i];
		if (c == 0x66) { opsize = true; d.pfx = 1; }
		else if (c == 0xF3) d.pfx = 2;
		else if (c == 0xF2) d.pfx = 3;
		else if (c == 0x67) adsize = true;
		else if (c == 0xF0 || c == 0x2E || c == 0x36 || c == 0x3E || c == 0x26 || c == 0x64 || c == 0x65) {}
		else break;
		if (i > 14)
			return d;
	}
	if ((b[i] & 0xF0) == 0x40)
		rex = b[i++];
	int vR = 0, vX = 0, vB = 0;
	if (b[i] == 0xC5) {
		d.vex = true;
		const uint8_t v = b[i + 1];
		vR = !(v & 0x80);
		d.pfx = v & 3 ? (v & 3) == 1 ? 1 : (v & 3) == 2 ? 2 : 3 : 0;
		d.map = 1;
		i += 2;
	} else if (b[i] == 0xC4 || b[i] == 0x62) {
		const bool evex = b[i] == 0x62;
		d.vex = true;
		const uint8_t v1 = b[i + 1], v2 = b[i + 2];
		vR = !(v1 & 0x80);
		vX = !(v1 & 0x40);
		vB = !(v1 & 0x20);
		d.map = v1 & (evex ? 0x07 : 0x1F);
		d.w = (v2 & 0x80) != 0;
		d.pfx = v2 & 3 ? (v2 & 3) == 1 ? 1 : (v2 & 3) == 2 ? 2 : 3 : 0;
		i += evex ? 4 : 3;
	}
	if (rex) {
		d.w = (rex & 8) != 0;
		vR = (rex >> 2) & 1;
		vX = (rex >> 1) & 1;
		vB = rex & 1;
	}
	if (!d.vex && b[i] == 0x0F) {
		++i;
		if (b[i] == 0x38) { d.map = 2; ++i; }
		else if (b[i] == 0x3A) { d.map = 3; ++i; }
		else d.map = 1;
	}
	const uint8_t op = d.op = b[i++];
	int immLen = 0;
	bool m = false;
	if (d.map == 0) {
		if (op < 0x40) {
			m = (op & 7) < 4;
			if ((op & 7) == 4) immLen = 1;
			if ((op & 7) == 5) immLen = opsize ? 2 : 4;
			if ((op & 7) >= 6) return d;  // push/pop seg, daa...: not in x64 code
		} else if (op < 0x50) {
			return d;  // REX handled above
		} else if (op < 0x60) {
		} else if (op == 0x63) m = true;
		else if (op == 0x68) immLen = opsize ? 2 : 4;
		else if (op == 0x69) { m = true; immLen = opsize ? 2 : 4; }
		else if (op == 0x6A) immLen = 1;
		else if (op == 0x6B) { m = true; immLen = 1; }
		else if (op >= 0x6C && op <= 0x6F) {}
		else if (op >= 0x70 && op <= 0x7F) immLen = 1;
		else if (op == 0x80 || op == 0x82 || op == 0x83) { m = true; immLen = 1; }
		else if (op == 0x81) { m = true; immLen = opsize ? 2 : 4; }
		else if (op >= 0x84 && op <= 0x8F) m = true;
		else if (op >= 0x90 && op <= 0x9F) {}
		else if (op >= 0xA0 && op <= 0xA3) immLen = adsize ? 4 : 8;
		else if (op == 0xA8) immLen = 1;
		else if (op == 0xA9) immLen = opsize ? 2 : 4;
		else if (op >= 0xA4 && op <= 0xAF) {}
		else if (op >= 0xB0 && op <= 0xB7) immLen = 1;
		else if (op >= 0xB8 && op <= 0xBF) immLen = d.w ? 8 : opsize ? 2 : 4;
		else if (op == 0xC0 || op == 0xC1 || op == 0xC6) { m = true; immLen = 1; }
		else if (op == 0xC7) { m = true; immLen = opsize ? 2 : 4; }
		else if (op == 0xC2 || op == 0xCA) immLen = 2;
		else if (op == 0xC8) immLen = 3;
		else if (op == 0xCD) immLen = 1;
		else if (op == 0xC3 || op == 0xC9 || op == 0xCB || op == 0xCC || op == 0xCF) {}
		else if (op >= 0xD0 && op <= 0xD3) m = true;
		else if (op >= 0xD8 && op <= 0xDF) m = true;
		else if (op >= 0xE0 && op <= 0xE7) immLen = 1;
		else if (op == 0xE8 || op == 0xE9) immLen = 4;
		else if (op == 0xEB) immLen = 1;
		else if (op >= 0xEC && op <= 0xEF) {}
		else if (op == 0xF6) m = true;  // imm8 for /0 /1, below
		else if (op == 0xF7) m = true;
		else if (op == 0xFE || op == 0xFF) m = true;
		else if (op == 0xF4 || op == 0xF5 || (op >= 0xF8 && op <= 0xFD)) {}
		else return d;
	} else if (d.map == 1) {
		if ((op >= 0x80 && op <= 0x8F)) immLen = 4;  // jcc rel32
		else if (op == 0x05 || op == 0x06 || op == 0x07 || op == 0x08 || op == 0x09 || op == 0x0B || op == 0x0E || (op >= 0x30 && op <= 0x37) ||
			op == 0x77 || op == 0xA0 || op == 0xA1 || op == 0xA2 || op == 0xA8 || op == 0xA9 || op == 0xAA || (op >= 0xC8 && op <= 0xCF))
			m = false;
		else
			m = true;
		if ((op >= 0x70 && op <= 0x73) || op == 0xA4 || op == 0xAC || op == 0xBA || op == 0xC2 || op == 0xC4 || op == 0xC5 || op == 0xC6)
			immLen = 1;
		if (d.vex && op == 0x77)
			m = false;
	} else if (d.map == 2) {
		m = true;
	} else if (d.map == 3) {
		m = true;
		immLen = 1;
	} else {
		return d;
	}
	d.modrm = m;
	if (m) {
		const uint8_t mr = b[i++];
		d.mod = mr >> 6;
		d.reg = ((mr >> 3) & 7) | (vR << 3);
		d.rm = (mr & 7) | (vB << 3);
		if (d.map == 0 && (op == 0xF6 || op == 0xF7) && ((mr >> 3) & 7) < 2)
			immLen = op == 0xF6 ? 1 : opsize ? 2 : 4;
		if (d.mod != 3) {
			int baseLow = mr & 7;
			if (baseLow == 4) {
				const uint8_t sib = b[i++];
				const int idx = ((sib >> 3) & 7) | (vX << 3);
				d.index = idx == 4 ? -1 : idx;
				d.scale = 1 << (sib >> 6);
				baseLow = sib & 7;
				d.base = (baseLow | (vB << 3));
				if (baseLow == 5 && d.mod == 0) {
					d.base = -1;
					memcpy(&d.disp, b + i, 4);
					i += 4;
				}
			} else if (baseLow == 5 && d.mod == 0) {
				d.base = 16;
				memcpy(&d.disp, b + i, 4);
				i += 4;
			} else {
				d.base = d.rm;
			}
			if (d.mod == 1) {
				d.disp = static_cast<int8_t>(b[i]);
				i += 1;
			} else if (d.mod == 2) {
				memcpy(&d.disp, b + i, 4);
				i += 4;
			}
		}
	} else {
		d.reg = (op & 7) | (vB << 3);  // register in the opcode (mov r,imm; push r)
	}
	if (immLen == 1) d.imm = static_cast<int8_t>(b[i]);
	else if (immLen == 2) d.imm = static_cast<int16_t>(b[i] | (b[i + 1] << 8));
	else if (immLen == 4) { int32_t v; memcpy(&v, b + i, 4); d.imm = v; }
	else if (immLen == 8) memcpy(&d.imm, b + i, 8);
	i += immLen;
	if (i > 15)
		return d;
	d.len = i;
	return d;
}

}  // namespace zbn
