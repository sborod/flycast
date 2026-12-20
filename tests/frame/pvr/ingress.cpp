// SPDX-License-Identifier: GPL-2.0-or-later
// Exercise the real SQ and DMA paths against the TA transition table.
#include "hw/pvr/ta.cpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <vector>

settings_t settings{};
TA_context *ta_ctx;
tad_context ta_tad;
static std::vector<HollyInterruptID> irqs;
void asic_RaiseInterrupt(HollyInterruptID id) { irqs.push_back(id); }
void asic_RaiseInterruptBothCLX(HollyInterruptID) { std::abort(); }
void GenericLog(LogTypes::LOG_LEVELS, LogTypes::LOG_TYPE, const char *, int, const char *, ...) {}
void fatal_error(const char *, ...) { std::abort(); }
[[noreturn]] void os_DebugBreak() { std::abort(); }

static SQBuffer word(u32 type, u32 list = 0, u8 control = 0)
{
	PCW pcw{};
	pcw.ParaType = type;
	pcw.ListType = list;
	pcw.obj_ctrl = control;
	SQBuffer buf;
	std::memset(buf.data, 0x5a, sizeof(buf));
	std::memcpy(buf.data, &pcw.full, sizeof(pcw.full));
	return buf;
}

int main()
{
	TA_context ctx{};
	ta_ctx = &ctx;
	const u32 noList = ta_fsm_cl;
	std::vector<SQBuffer> storage(TA_DATA_SIZE / sizeof(SQBuffer));
	ta_tad.Reset(reinterpret_cast<u8 *>(storage.data()));
	for (unsigned state = TAS_NS; state <= TAS_MLV64_H; ++state)
		for (unsigned ctrl = 0; ctrl < 256; ++ctrl)
		{
			ta_cur_state = state;
			const auto vertex = word(ParamType_Vertex_Parameter, 0, ctrl);
			const unsigned key = (state << 8) | (ParamType_Vertex_Parameter << 5) | ((ctrl >> 2) & 31);
			auto *dst = ta_tad.thd_data;
			ta_vtx_data32(&vertex);
			assert(ta_cur_state == (ta_fsm[key] & 15));
			assert(ta_tad.thd_data == dst + sizeof(vertex) && !std::memcmp(dst, &vertex, sizeof(vertex)));
		}
	assert(irqs.empty());

	const auto vertex = word(ParamType_Vertex_Parameter);
	const auto end = word(ParamType_End_Of_List);
	const SQBuffer stream[] = {
		word(ParamType_Polygon_or_Modifier_Volume), vertex, vertex, end,
		word(ParamType_Sprite, ListType_Translucent), vertex, end, end,
		word(ParamType_Polygon_or_Modifier_Volume, ListType_Opaque_Modifier_Volume), vertex, vertex, end
	};
	// The first end word after the sprite vertex is payload, even when
	// the DMA boundary falls between its two halves.
	for (unsigned split = 0; split <= std::size(stream); ++split)
	{
		ta_tad.Clear();
		ta_cur_state = TAS_NS;
		ta_fsm_cl = noList;
		irqs.clear();
		for (unsigned i = 0; i < split; ++i)
			ta_vtx_data32(&stream[i]);
		ta_vtx_data(stream + split, std::size(stream) - split);
		assert(ta_cur_state == TAS_NS && ta_fsm_cl == noList);
		assert(ta_tad.thd_data == ta_tad.thd_root + sizeof(stream));
		assert(!std::memcmp(ta_tad.thd_root, stream, sizeof(stream)));
		assert((irqs == std::vector<HollyInterruptID>{holly_OPAQUE, holly_TRANS, holly_OPAQUEMOD}));
	}

	ta_cur_state = TAS_PLV32;
	ta_tad.thd_data = ta_tad.thd_root + TA_DATA_SIZE - sizeof(SQBuffer);
	ta_vtx_data32(&vertex);
	ta_vtx_data32(&end);
	assert(ta_cur_state == TAS_PLV32 && ta_tad.thd_data == ta_tad.thd_root + TA_DATA_SIZE);
	assert(irqs.size() == 4 && irqs.back() == holly_MATR_NOMEM);
	assert(!std::memcmp(&storage.back(), &vertex, sizeof(vertex)));
	std::puts("TA: 2048 vertex transitions, mixed SQ/DMA lists, interrupts and capacity passed");
}
