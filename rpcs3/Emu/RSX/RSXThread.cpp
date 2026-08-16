#include "stdafx.h"
#include "RSXThread.h"

#include "Capture/rsx_capture.h"
#include "Common/surface_store.h"
#include "Core/RSXReservationLock.hpp"
#include "Core/RSXEngLock.hpp"
#include "Core/RSXRendererFactory.h"
#include "Host/MM.h"
#include "Host/RSXDMAWriter.h"
#include "NV47/HW/context.h"
#include "NV47/HW/context_accessors.define.h"
#include "Program/GLSLCommon.h"
#include "rsx_methods.h"

#include "gcm_printing.h"
#include "RSXDisAsm.h"

#include "Emu/System.h"
#include "Emu/system_utils.hpp"
#include "Emu/Cell/PPUThread.h"
#include "Emu/Cell/timers.hpp"
#include "Emu/Cell/lv2/sys_event.h"
#include "Emu/Cell/lv2/sys_process.h"
#include "Emu/Cell/lv2/sys_time.h"
#include "Emu/Cell/Modules/cellGcmSys.h"
#include "util/serialization_ext.hpp"
#include "Overlays/overlay_perf_metrics.h"
#include "Overlays/overlay_debug_overlay.h"
#include "Overlays/overlay_manager.h"

#include "Utilities/date_time.h"
#include "Utils/rsx_serde.hpp"

#include "util/asm.hpp"

#include <span>
#include <thread>
#include <unordered_set>


#define CMD_DEBUG 0

atomic_t<bool> g_user_asked_for_recording = false;
atomic_t<bool> g_user_asked_for_screenshot = false;
atomic_t<bool> g_user_asked_for_frame_capture = false;
atomic_t<bool> g_disable_frame_limit = false;
rsx::frame_trace_data frame_debug;
rsx::frame_capture_data frame_capture;

extern CellGcmOffsetTable offsetTable;
extern thread_local std::string(*g_tls_log_prefix)();
extern atomic_t<u32> g_lv2_preempts_taken;

LOG_CHANNEL(perf_log, "PERF");

template <>
bool serialize<rsx::rsx_state>(utils::serial& ar, rsx::rsx_state& o)
{
	ar(o.transform_program);

	// Work around for old RSX captures.
	// RSX capture and savestates both call this method.
	// We do not want to grab transform constants if it is not savestate capture.
	const bool is_savestate_capture = thread_ctrl::get_current() && thread_ctrl::get_name().find("Emu State Capture Thread") != umax;
	if (GET_SERIALIZATION_VERSION(global_version) || is_savestate_capture)
	{
		ar(o.transform_constants);
	}

	return ar(o.registers);
}

template <>
bool serialize<rsx::frame_capture_data>(utils::serial& ar, rsx::frame_capture_data& o)
{
	ar(o.magic, o.version, o.LE_format);

	if (o.magic != rsx::c_fc_magic || o.version != rsx::c_fc_version || o.LE_format != u32{std::endian::little == std::endian::native})
	{
		return false;
	}

	return ar(o.tile_map, o.memory_map, o.memory_data_map, o.display_buffers_map, o.replay_commands, o.reg_state);
}

template <>
bool serialize<rsx::frame_capture_data::memory_block_data>(utils::serial& ar, rsx::frame_capture_data::memory_block_data& o)
{
	return ar(o.data);
}

template <>
bool serialize<rsx::frame_capture_data::replay_command>(utils::serial& ar, rsx::frame_capture_data::replay_command& o)
{
	return ar(o.rsx_command, o.memory_state, o.tile_state, o.display_buffer_state);
}

template <>
bool serialize<rsx::rsx_iomap_table>(utils::serial& ar, rsx::rsx_iomap_table& o)
{
	// We do not need more than that
	ar(std::span(o.ea.data(), 512));

	if (!ar.is_writing())
	{
		// Populate o.io
		for (const atomic_t<u32>& ea_addr : o.ea)
		{
			const u32& addr = ea_addr.raw();

			if (addr != umax)
			{
				o.io[addr >> 20].raw() = static_cast<u32>(&ea_addr - o.ea.data()) << 20;
			}
		}
	}

	return true;
}
namespace rsx
{
	u32 get_address(u32 offset, u32 location, u32 size_to_check, std::source_location src_loc)
	{
		ensure(cpu_thread::get_current()->id_type() == 0x55);
		const auto render = get_current_renderer();
		std::string_view msg;

		switch (location)
		{
		case CELL_GCM_CONTEXT_DMA_MEMORY_FRAME_BUFFER:
		case CELL_GCM_LOCATION_LOCAL:
		{
			const u32 local_size = render->lv2_rsx_process->local_mem_size;

			if (offset < local_size && local_size - offset >= size_to_check)
			{
				return rsx::constants::local_mem_base + offset;
			}

			msg = "Local RSX offset out of range!"sv;
			break;
		}

		case CELL_GCM_CONTEXT_DMA_MEMORY_HOST_BUFFER:
		case CELL_GCM_LOCATION_MAIN:
		{
			if (const u32 ea = render->lv2_context->iomap_table.get_addr(offset); ea != umax)
			{
				if (size_to_check <= 1 || (offset < render->lv2_context->main_mem_size && render->lv2_context->main_mem_size - offset >= size_to_check))
				{
					bool ok = true;

					for (u32 offs_index = 0x100000; offs_index < size_to_check + (offset & 0xfffff); offs_index += 0x100000)
					{
						// This check does not check continuity but rather that it's mapped at all
						if (render->lv2_context->iomap_table.get_addr(offset + offs_index) == umax)
						{
							ok = false;
						}
					}

					if (ok)
					{
						if (!size_to_check || vm::check_addr(ea, 0, size_to_check))
						{
							return ea;
						}
					}
				}
			}

			msg = "RSXIO memory not mapped!"sv;
			break;
		}

		case CELL_GCM_CONTEXT_DMA_REPORT_LOCATION_LOCAL:
		{
			if (offset < sizeof(RsxReports::report) /*&& (offset % 0x10) == 0*/)
			{
				return render->lv2_context->label_addr + ::offset32(&RsxReports::report) + offset;
			}

			msg = "Local RSX REPORT offset out of range!"sv;
			break;
		}

		case CELL_GCM_CONTEXT_DMA_REPORT_LOCATION_MAIN:
		{
			if (const u32 ea = offset < 0x1000000 ? render->lv2_context->iomap_table.get_addr(0x0e000000 + offset) : -1; ea != umax)
			{
				if (!size_to_check || vm::check_addr(ea, 0, size_to_check))
				{
					return ea;
				}
			}

			msg = "RSXIO REPORT memory not mapped!"sv;
			break;
		}

		// They are handled elsewhere for targeted methods, so it's unexpected for them to be passed here
		case CELL_GCM_CONTEXT_DMA_TO_MEMORY_GET_NOTIFY0:
		case CELL_GCM_CONTEXT_DMA_TO_MEMORY_GET_NOTIFY1:
		case CELL_GCM_CONTEXT_DMA_TO_MEMORY_GET_NOTIFY2:
		case CELL_GCM_CONTEXT_DMA_TO_MEMORY_GET_NOTIFY3:
		case CELL_GCM_CONTEXT_DMA_TO_MEMORY_GET_NOTIFY4:
		case CELL_GCM_CONTEXT_DMA_TO_MEMORY_GET_NOTIFY5:
		case CELL_GCM_CONTEXT_DMA_TO_MEMORY_GET_NOTIFY6:
		case CELL_GCM_CONTEXT_DMA_TO_MEMORY_GET_NOTIFY7:
			msg = "CELL_GCM_CONTEXT_DMA_TO_MEMORY_GET_NOTIFYx"sv; break;

		case CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_0:
		case CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_1:
		case CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_2:
		case CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_3:
		case CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_4:
		case CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_5:
		case CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_6:
		case CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_7:
			msg = "CELL_GCM_CONTEXT_DMA_NOTIFY_MAIN_x"sv; break;

		case CELL_GCM_CONTEXT_DMA_SEMAPHORE_RW:
		case CELL_GCM_CONTEXT_DMA_SEMAPHORE_R:
		{
			if (offset < sizeof(RsxReports::semaphore) /*&& (offset % 0x10) == 0*/)
			{
				return render->lv2_context->label_addr + offset;
			}

			msg = "DMA SEMAPHORE offset out of range!"sv;
			break;
		}

		case CELL_GCM_CONTEXT_DMA_DEVICE_RW:
		case CELL_GCM_CONTEXT_DMA_DEVICE_R:
		{
			if (offset < 0x100000 /*&& (offset % 0x10) == 0*/)
			{
				return render->lv2_rsx_process->device_addr[8] + offset;
			}

			// TODO: What happens here? It could wrap around or access other segments of rsx internal memory etc
			// Or can simply throw access violation error
			msg = "DMA DEVICE offset out of range!"sv;
			break;
		}

		default:
		{
			msg = "Invalid location!"sv;
			break;
		}
		}

		if (size_to_check)
		{
			// Allow failure if specified size
			// This is to allow accurate recovery for failures
			rsx_log.warning("rsx::get_address(offset=0x%x, location=0x%x, size=0x%x): %s%s", offset, location, size_to_check, msg, src_loc);
			return 0;
		}

		fmt::throw_exception("rsx::get_address(offset=0x%x, location=0x%x): %s%s", offset, location, msg, src_loc);
	}

	extern void set_rsx_yield_flag() noexcept
	{
		if (auto rsx = get_current_renderer())
		{
			if (g_cfg.core.allow_rsx_cpu_preempt)
			{
				rsx->state += cpu_flag::yield;
			}
		}
	}

	extern void set_native_ui_flip()
	{
		if (auto rsxthr = rsx::get_current_renderer())
		{
			rsxthr->async_flip_requested |= rsx::thread::flip_request::native_ui;
		}
	}

	static bool evaluate_programmable_blending_state(rsx::context* ctx, u32& fragment_ctrl)
	{
		const bool is_blend_config_dirty = RSX(ctx)->m_graphics_state.test(rsx::blend_config_dirty);
		RSX(ctx)->m_graphics_state.clear(rsx::blend_config_dirty);

		const auto blend_enable_mask = REGS(ctx)->blend_enabled_mask() & REGS(ctx)->surface_color_target_mask();
		const bool programmable_blend_active = !!(fragment_ctrl & RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING);
		const bool is_blending_active = !!blend_enable_mask && !REGS(ctx)->logic_op_enabled();

		if (!is_blending_active && !programmable_blend_active)
		{
			return false;
		}

		if (!is_blending_active)
		{
			fragment_ctrl &= ~RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING;
			return true;
		}

		if (g_cfg.video.disable_hardware_blending)
		{
			fragment_ctrl |= RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING;
			return !programmable_blend_active;
		}

		// We actually need to handle this, we're still blending
		const auto is_signed_equation = [](rsx::blend_equation equation)
		{
			switch (equation)
			{
			case rsx::blend_equation::add_signed:
			case rsx::blend_equation::reverse_add_signed:
			case rsx::blend_equation::reverse_subtract_signed:
				return true;
			default:
				return false;
			}
		};

		const auto factor_references_alpha = [](rsx::blend_factor factor)
		{
			switch (factor)
			{
			case rsx::blend_factor::src_alpha:
			case rsx::blend_factor::one_minus_src_alpha:
			case rsx::blend_factor::dst_alpha:
			case rsx::blend_factor::one_minus_dst_alpha:
			case rsx::blend_factor::src_alpha_saturate:
				return true;
			default:
				return false;
			}
		};

		const auto shader_writes_alpha = [&]()
		{
			for (u32 i = 0, mask = blend_enable_mask; !!mask; mask >>= 1, i++)
			{
				if (REGS(ctx)->color_mask_a(i))
				{
					return true;
				}
			}
			return false;
		};

		bool need_programmable_blending = false;
		const auto surface_format = REGS(ctx)->surface_color();

		switch (surface_format)
		{
		case surface_color_format::x1r5g5b5_z1r5g5b5:
		case surface_color_format::x1r5g5b5_o1r5g5b5:
		case surface_color_format::x8r8g8b8_z8r8g8b8:
		case surface_color_format::x8r8g8b8_o8r8g8b8:
		case surface_color_format::x8b8g8r8_z8b8g8r8:
		case surface_color_format::x8b8g8r8_o8b8g8r8:
			// Force PB if alpha is read in the RGB factors or A is written without passthrough.
			if (factor_references_alpha(REGS(ctx)->blend_func_sfactor_rgb()) ||
				factor_references_alpha(REGS(ctx)->blend_func_dfactor_rgb()))
			{
				need_programmable_blending = true;
			}
			else
			{
				need_programmable_blending = shader_writes_alpha() && (
					REGS(ctx)->blend_equation_a() == rsx::blend_equation::reverse_subtract ||
					REGS(ctx)->blend_equation_a() == rsx::blend_equation::min ||
					REGS(ctx)->blend_equation_a() == rsx::blend_equation::max ||
					REGS(ctx)->blend_func_sfactor_a() != rsx::blend_factor::one ||
					REGS(ctx)->blend_func_dfactor_a() != rsx::blend_factor::zero);
			}
			break;
		case surface_color_format::b8:
		case surface_color_format::g8b8:
			// These 2 don't accept custom factors anyway
			[[ fallthrough ]];
		default:
			need_programmable_blending = need_programmable_blending ||
				is_signed_equation(REGS(ctx)->blend_equation_rgb()) ||
				is_signed_equation(REGS(ctx)->blend_equation_a());
			break;
		}

		if (need_programmable_blending && is_blend_config_dirty)
		{
			RSX(ctx)->m_graphics_state.set(rsx::fragment_state_dirty);
		}

		if (need_programmable_blending == programmable_blend_active)
		{
			return false;
		}

		if (!need_programmable_blending)
		{
			fragment_ctrl &= ~RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING;
			return true;
		}

		fragment_ctrl |= RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING;
		return true;
	}

	std::pair<u32, u32> interleaved_range_info::calculate_required_range(u32 first, u32 count)
	{
		if (vertex_range.second)
		{
			// Cached result
			return vertex_range;
		}

		if (single_vertex)
		{
			return { 0, 1 };
		}

		const u32 max_index = (first + count) - 1;
		u32 _max_index = 0;
		u32 _min_index = first;

		u32 frequencies[rsx::limits::vertex_count];
		u32 freq_count = REGS(ctx)->current_draw_clause.command == rsx::draw_command::indexed ? 0 : u32{umax};
		u32 max_result_by_division = 0; // Guaranteed maximum

		for (const auto &attrib : locations)
		{
			if (attrib.frequency <= 1) [[likely]]
			{
				freq_count = umax;
				_max_index = max_index;
			}
			else
			{
				if (attrib.modulo)
				{
					if (max_index >= attrib.frequency)
					{
						// Actually uses the modulo operator
						_min_index = 0;
						_max_index = std::max<u32>(_max_index, attrib.frequency - 1);

						if (max_result_by_division < _max_index)
						{
							if (freq_count != umax)
							{
								if (std::find(frequencies, frequencies + freq_count, attrib.frequency) == frequencies + freq_count)
								{
									frequencies[freq_count++] = attrib.frequency;
								}
							}
						}
					}
					else
					{
						// Same as having no modulo
						_max_index = max_index;
						freq_count = umax;
					}
				}
				else
				{
					// Division operator
					_min_index = std::min(_min_index, first / attrib.frequency);
					_max_index = std::max<u32>(_max_index, utils::aligned_div(max_index, attrib.frequency));

					if (freq_count > 0 && freq_count != umax)
					{
						const u32 max = utils::aligned_div(max_index, attrib.frequency);
						max_result_by_division = std::max<u32>(max_result_by_division, max);

						// Discard lower frequencies because it has been proven that there are indices higher than them
						const usz discard_cnt = frequencies + freq_count - std::remove_if(frequencies, frequencies + freq_count, [&max_result_by_division](u32 freq)
						{
							return freq <= max_result_by_division;
						});

						freq_count -= static_cast<u32>(discard_cnt);
					}
				}
			}
		}

		while (freq_count > 0 && freq_count != umax)
		{
			const rsx::index_array_type index_type = REGS(ctx)->current_draw_clause.is_immediate_draw ?
				rsx::index_array_type::u32 :
				REGS(ctx)->index_type();

			const u32 index_size = index_type == rsx::index_array_type::u32 ? 4 : 2;

			const auto render = rsx::get_current_renderer();

			// If we can access a bit a more memory than required - do it
			// The alternative would be re-iterating again over all of them
			if (get_location(real_offset_address) == CELL_GCM_LOCATION_LOCAL)
			{
				if (utils::add_saturate<u32>(real_offset_address - rsx::constants::local_mem_base, (_max_index + 1) * attribute_stride) <= render->lv2_rsx_process->local_mem_size)
				{
					break;
				}
			}
			else if (real_offset_address % 0x100000 + (_max_index + 1) * attribute_stride <= 0x100000)//(vm::check_addr(real_offset_address, vm::page_readable, (_max_index + 1) * attribute_stride))
			{
				break;
			}

			_max_index = 0;

			const auto re_evaluate = [&] <typename T> (const std::byte* ptr, T)
			{
				const u64 restart = REGS(ctx)->restart_index_enabled() ? REGS(ctx)->restart_index() : u64{umax};

				for (u32 _index = first; _index < first + count; _index++)
				{
					const auto value = read_from_ptr_unsafe<be_t<T>>(ptr, _index * sizeof(T));

					if (value == restart)
					{
						continue;
					}

					for (u32 freq_it = 0; freq_it < freq_count; freq_it++)
					{
						const auto res = value % frequencies[freq_it];

						if (res > _max_index)
						{
							_max_index = res;
						}
					}
				}
			};

			const auto element_push_buffer = render->draw_processor()->element_push_buffer();
			if (index_size == 4)
			{
				if (!element_push_buffer.empty()) [[unlikely]]
				{
					// Indices provided via immediate mode
					re_evaluate(reinterpret_cast<const std::byte*>(element_push_buffer.data()), u32{});
				}
				else
				{
					const u32 address = (0 - index_size) & get_address(ctx, REGS(ctx)->index_array_address(), REGS(ctx)->index_array_location());
					re_evaluate(vm::get_super_ptr<std::byte>(address), u32{});
				}
			}
			else
			{
				if (!element_push_buffer.empty()) [[unlikely]]
				{
					// Indices provided via immediate mode
					re_evaluate(reinterpret_cast<const std::byte*>(element_push_buffer.data()), u16{});
				}
				else
				{
					const u32 address = (0 - index_size) & get_address(ctx, REGS(ctx)->index_array_address(), REGS(ctx)->index_array_location());
					re_evaluate(vm::get_super_ptr<std::byte>(address), u16{});
				}
			}

			break;
		}

		ensure(_max_index >= _min_index);
		vertex_range = { _min_index, (_max_index - _min_index) + 1 };
		return vertex_range;
	}

	void tiled_region::write(const void *src, u32 width, u32 height, u32 pitch)
	{
		if (!tile)
		{
			memcpy(ptr, src, height * pitch);
			return;
		}

		const u32 offset_x = base % tile->pitch;
		const u32 offset_y = base / tile->pitch;

		switch (tile->comp)
		{
		case CELL_GCM_COMPMODE_C32_2X1:
		case CELL_GCM_COMPMODE_DISABLED:
			for (u32 y = 0; y < height; ++y)
			{
				memcpy(ptr + (offset_y + y) * tile->pitch + offset_x, static_cast<const u8*>(src) + pitch * y, pitch);
			}
			break;
			/*
		case CELL_GCM_COMPMODE_C32_2X1:
			for (u32 y = 0; y < height; ++y)
			{
				const u32* src_line = reinterpret_cast<const u32*>(static_cast<const u8*>(src) + pitch * y);
				u32* dst_line = reinterpret_cast<u32*>(ptr + (offset_y + y) * tile->pitch + offset_x);

				for (u32 x = 0; x < width; ++x)
				{
					u32 value = src_line[x];

					dst_line[x * 2 + 0] = value;
					dst_line[x * 2 + 1] = value;
				}
			}
			break;
			*/
		case CELL_GCM_COMPMODE_C32_2X2:
			for (u32 y = 0; y < height; ++y)
			{
				const u32* src_line = reinterpret_cast<const u32*>(static_cast<const u8*>(src) + pitch * y);
				u32* line_0 = reinterpret_cast<u32*>(ptr + (offset_y + y * 2 + 0) * tile->pitch + offset_x);
				u32* line_1 = reinterpret_cast<u32*>(ptr + (offset_y + y * 2 + 1) * tile->pitch + offset_x);

				for (u32 x = 0; x < width; ++x)
				{
					u32 value = src_line[x];

					line_0[x * 2 + 0] = value;
					line_0[x * 2 + 1] = value;
					line_1[x * 2 + 0] = value;
					line_1[x * 2 + 1] = value;
				}
			}
			break;
		default:
			fmt::throw_exception("Bad tile compression type (%d)!", tile->comp);
		}
	}

	void tiled_region::read(void *dst, u32 width, u32 height, u32 pitch)
	{
		if (!tile)
		{
			memcpy(dst, ptr, height * pitch);
			return;
		}

		u32 offset_x = base % tile->pitch;
		u32 offset_y = base / tile->pitch;

		switch (tile->comp)
		{
		case CELL_GCM_COMPMODE_C32_2X1:
		case CELL_GCM_COMPMODE_DISABLED:
			for (u32 y = 0; y < height; ++y)
			{
				memcpy(static_cast<u8*>(dst) + pitch * y, ptr + (offset_y + y) * tile->pitch + offset_x, pitch);
			}
			break;
			/*
		case CELL_GCM_COMPMODE_C32_2X1:
			for (u32 y = 0; y < height; ++y)
			{
				const u32* src_line = reinterpret_cast<const u32*>(ptr + (offset_y + y) * tile->pitch + offset_x);
				u32* dst_line = reinterpret_cast<u32*>(static_cast<u8*>(dst) + pitch * y);

				for (u32 x = 0; x < width; ++x)
				{
					dst_line[x] = src_line[x * 2 + 0];
				}
			}
			break;
			*/
		case CELL_GCM_COMPMODE_C32_2X2:
			for (u32 y = 0; y < height; ++y)
			{
				const u32* src_line = reinterpret_cast<const u32*>(ptr + (offset_y + y * 2 + 0) * tile->pitch + offset_x);
				u32* dst_line = reinterpret_cast<u32*>(static_cast<u8*>(dst) + pitch * y);

				for (u32 x = 0; x < width; ++x)
				{
					dst_line[x] = src_line[x * 2 + 0];
				}
			}
			break;
		default:
			fmt::throw_exception("Bad tile compression type (%d)!", tile->comp);
		}
	}

	thread::~thread()
	{
		g_access_violation_handler = nullptr;

		release_backend_resources();
		m_renderer.reset();
	}

	void thread::save(utils::serial& ar)
	{
		[[maybe_unused]] const s32 version = GET_OR_USE_SERIALIZATION_VERSION(ar.is_writing(), rsx);

		// Device
		ar(iomap_table, tiles, zculls, enable_second_vhandler, requested_vsync);
		ar(device_addr, local_mem_size);
		m_display.save(ar);

		// Contexts and FIFO channels
		if (ar.is_writing())
		{
			// The current context's channel is live
			save_fifo_channel(m_ctx->fifo);

			reader_lock lock(m_contexts_lock);
			ar(::size32(m_contexts), m_ctx->id());

			for (const auto& [id, ctx] : m_contexts)
			{
				ar(id);
				save_context(ar, *ctx);
			}

			// The method the puller was executing, if it has to run again
			if (fifo_ctrl && state & cpu_flag::again)
			{
				ar(fifo_ctrl->get_remaining_args_count() + 1);
				ar(fifo_ctrl->last_cmd());
			}
			else
			{
				ar(u32{0});
			}

			return;
		}

		u32 count = 0, bound_id = 0;
		ar(count, bound_id);

		for (u32 i = 0; i < count; i++)
		{
			const u32 id{ar};
			context* ctx = id ? create_context(id) : m_contexts.at(0).get();
			save_context(ar, *ctx);
		}

		if (u32 restore_count{ar})
		{
			restore_fifo_count = restore_count;
			ar(restore_fifo_cmd);
		}

		// Nothing is bound to the renderer yet. Load the saved context's FIFO channel.
		m_ctx = m_contexts.at(bound_id).get();
		load_fifo_channel(m_ctx->fifo);
		restore_fifo_position = m_ctx->fifo.get;
	}

	context* thread::find_context(u32 id)
	{
		reader_lock lock(m_contexts_lock);

		const auto found = m_contexts.find(id);
		return found != m_contexts.end() ? found->second.get() : nullptr;
	}

	bool thread::has_unsent_gcm_events()
	{
		bool result = false;
		for_each_context([&](context* ctx)
		{
			result |= !!ctx->fw.unsent_gcm_events;
		});

		return result;
	}

	void thread::save_context(utils::serial& ar, context& ctx)
	{
		[[maybe_unused]] const s32 version = GET_OR_USE_SERIALIZATION_VERSION(ar.is_writing(), rsx);

		ar(*ctx.register_state);
		for (auto& v : ctx.draw_processor.m_vertex_push_buffers)
		{
			ar(v.attr, v.size, v.type, v.vertex_count, v.dword_count, v.data);
		}

		ar(ctx.draw_processor.m_element_push_buffer, ctx.fb.zcull_surface_active, ctx.fb.surface_info, ctx.fb.depth_surface_info, ctx.fb.layout);
		ar(ctx.display_buffers, ctx.display_buffers_count, ctx.current_display_buffer);
		ar(ctx.in_begin_end, ctx.register_state->current_draw_clause);
		ar(ctx.fw.label_addr, ctx.fw.main_mem_size, ctx.fw.rsx_event_port, ctx.fw.driver_info, ctx.fw.unsent_gcm_events);

		if (ar.is_writing() || version >= 9)
		{
			ar(ctx.fw.is_fifo_rsx_local);
		}

		auto& channel = ctx.fifo;
		ar(channel.dma_address, channel.get, channel.ret_addr, channel.saved_ret_addr, channel.restore_point);

		if (!ar.is_writing())
		{
			channel.ctrl = channel.dma_address ? vm::_ptr<RsxDmaControl>(channel.dma_address) : nullptr;
		}
	}

	void thread::save_fifo_channel(FIFO::channel_state& channel) const
	{
		channel.ctrl = ctrl;
		channel.dma_address = dma_address;
		channel.get = fifo_ctrl ? fifo_ctrl->get_pos() : (ctrl ? u32{ctrl->get} : 0);
		channel.ret_addr = fifo_ret_addr;
		channel.saved_ret_addr = saved_fifo_ret;
		channel.restore_point = restore_point;
		channel.puller_state = performance_counters.state;
		channel.flattener = m_flattener;
	}

	void thread::load_fifo_channel(const FIFO::channel_state& channel)
	{
		ctrl = channel.ctrl;
		dma_address = channel.dma_address;
		fifo_ret_addr = channel.ret_addr;
		saved_fifo_ret = channel.saved_ret_addr;
		restore_point = channel.restore_point;
		performance_counters.state = channel.puller_state;
		m_flattener = channel.flattener;

		if (fifo_ctrl && ctrl)
		{
			fifo_ctrl->set_channel(ctrl);
			fifo_ctrl->set_get(channel.get);
		}
	}

	bool thread::can_switch_context() const
	{
		return !m_ctx->in_begin_end && (!fifo_ctrl || !fifo_ctrl->get_remaining_args_count());
	}

	void thread::schedule_contexts()
	{
		// Very basic round-robin scheduler.
		if (performance_counters.state == FIFO::state::running &&
			++m_ctx_quantum_ticks < context_quantum_ticks)
		{
			return;
		}

		if (!can_switch_context())
		{
			return;
		}

		m_ctx_quantum_ticks = 0;

		// Speedup - common case. One internal context (id=0) and one real one (usually 0x5555'5555)
		if (m_ctx->id() != 0 && m_context_count <= 2) [[ likely ]]
		{
			// Nothing to switch to
			return;
		}

		// Next context after the bound one with commands waiting
		u32 next = umax;
		{
			reader_lock lock(m_contexts_lock);

			// There'll only ever be at most 3 contexts in practice.
			// One system (VSH), one game (GCM) and one internal one.
			for (const auto& [ctx_id, ctx] : m_contexts)
			{
				if (ctx_id == m_ctx->id())
				{
					continue;
				}

				if (const auto channel_ctrl = ctx->fifo.ctrl;
					channel_ctrl && channel_ctrl->get != (channel_ctrl->put & ~3))
				{
					next = ctx_id;
					break;
				}
			}
		}

		if (next != umax)
		{
			bind_context(next);
		}
	}

	thread::thread(utils::serial* _ar)
		: cpu_thread(0x5555'5555)
	{
		// Context 0 must be the first thing created.
		m_contexts.emplace(0, std::make_unique<context>(0, this));
		m_context_count = 1;
		bind_context(0);

		g_access_violation_handler = [this](u32 address, bool is_writing)
		{
			rsx::mm_flush(address);

			const auto handle_fault = [&]()
			{
				bool handled = false;
				if (m_renderer)
				{
					for_each_context([&](context* ctx)
					{
						handled |= m_renderer->on_access_violation(ctx, address, is_writing);
					});
				}
				return handled;
			};

			bool handled = false;
			if (is_current_thread())
			{
				// This thread is the only writer. It can fault while releasing resources and must not wait on itself.
				handled = handle_fault();
			}
			else
			{
				reader_lock lock(m_renderer_lock);
				handled = handle_fault();
			}

			return handled || zcull_ctrl->on_access_violation(address);
		};

		g_user_asked_for_frame_capture = false;

		m_display.init(this, &m_display_out);

		// The ZCULL unit belongs to the thread. The renderer only provides the host queries.
		zcull_ctrl = std::make_unique<reports::ZCULL_control>();

		if (g_cfg.misc.use_native_interface && (g_cfg.video.renderer == video_renderer::opengl || g_cfg.video.renderer == video_renderer::vulkan))
		{
			m_overlay_manager = g_fxo->init<rsx::overlays::display_manager>(0);

			if (g_cfg.misc.play_music_during_boot)
			{
				if (const std::string audio_path = rpcs3::utils::get_game_content_path(game_content_type::content_sound); !audio_path.empty())
				{
					m_overlay_manager->start_audio(audio_path);
				}
			}
		}

		// The renderer is created last, after any savestate data is loaded
		const auto create_renderer = [this]()
		{
			m_renderer = make_render_backend(g_cfg.video.renderer, m_ctx, &m_display_out);
			m_renderer_info = m_renderer->logical_id();
		};

		if (!_ar)
		{
			add_remove_flags({}, cpu_flag::stop); // TODO: Remove workaround
			create_renderer();
			return;
		}

		add_remove_flags(cpu_flag::suspend, cpu_flag::stop);

		serialized = true;
		save(*_ar);

		if (ctrl)
		{
			rsx_thread_running = true;
		}

		if (g_cfg.savestate.start_paused)
		{
			// Allow to render a whole frame within this emulation session so there won't be missing graphics
			m_display.pause_after_flips(2);
		}

		create_renderer();
	}

	avconf::avconf(utils::serial& ar)
	{
		save(ar);
	}

	void avconf::save(utils::serial& ar)
	{
		[[maybe_unused]] const s32 version = GET_OR_USE_SERIALIZATION_VERSION(ar.is_writing(), rsx);

		if (!ar.is_writing() && version < 3)
		{
			// Be compatible with previous bitwise serialization
			ar(std::span<u8>(reinterpret_cast<u8*>(this), ::offset32(&avconf::scan_mode)));
			ar.pos += utils::align<usz>(::offset32(&avconf::scan_mode), alignof(avconf)) - ::offset32(&avconf::scan_mode);
			return;
		}

		ar(stereo_enabled, format, aspect, resolution_id, scanline_pitch, gamma, resolution_x, resolution_y, state, scan_mode);
	}

	void thread::capture_frame(const std::string& name) const
	{
		frame_trace_data::draw_state draw_state{};

		draw_state.programs = m_renderer->get_programs();
		draw_state.name = name;
		frame_debug.draw_calls.emplace_back(std::move(draw_state));
	}

	void thread::begin()
	{
		m_ctx->core.begin();
	}

	void thread::end()
	{
		m_ctx->core.end();
	}

	void thread::discard_draw()
	{
		m_ctx->core.discard_draw();
	}

	void thread::clear_surface(u32 arg)
	{
		m_ctx->core.clear(arg);
	}

	u64 thread::get_cycles()
	{
		if (thread_base* host_thread = m_host_thread.load())
		{
			return host_thread->get_cycles();
		}

		return 0;
	}

	void thread::cpu_task()
	{
		m_host_thread = thread_ctrl::get_current();

		while (Emu.IsReady())
		{
			Emu.WaitReady();
		}

		do
		{
			on_task();

			state -= cpu_flag::ret;
		}
		while (!is_stopped());

		on_exit();
	}

	void thread::cpu_wait(bs_t<cpu_flag> old)
	{
		if (external_interrupt_lock)
		{
			wait_pause();
		}

		if ((state & (cpu_flag::dbg_global_pause + cpu_flag::exit)) == cpu_flag::dbg_global_pause)
		{
			// Wait 16ms during emulation pause. This reduces cpu load while still giving us the chance to render overlays.
			do_local_task(rsx::FIFO::state::paused);
			thread_ctrl::wait_on(state, old, 16000);
		}
		else
		{
			m_renderer->on_semaphore_acquire_wait();
			std::this_thread::yield();
		}
	}

	namespace nv4097
	{
		void set_render_mode(context* rsx, u32, u32 arg);
	}

	void thread::on_task()
	{
		g_tls_log_prefix = [] -> std::string
		{
			const auto rsx = get_current_renderer();
			return fmt::format("RSX[%d] [0x%07x]", rsx->lv2_context_id % 16, rsx->ctrl && rsx->lv2_context && rsx->lv2_context->dma_address ? +rsx->ctrl->get : 0);
		};

		if (!serialized) REGS(m_ctx)->init();

		rsx::overlays::reset_performance_overlay();
		rsx::overlays::reset_debug_overlay();

		if (!is_initialized)
		{
			g_fxo->get<rsx::dma_manager>().init();
			m_renderer->on_init();
			create_backend_resources();

			if (m_ctx->in_begin_end)
			{
				// on_init should have prepared the backend resources
				// Run draw call warmup again if the savestate happened mid-draw
				ensure(serialized);
				begin();
			}
		}

		is_initialized = true;
		is_initialized.notify_all();

		zcull_ctrl->set_provider(m_renderer->occlusion_queries());

		check_zcull_status(false);
		nv4097::set_render_mode(m_ctx, 0, REGS(m_ctx)->registers[NV4097_SET_RENDER_ENABLE]);

		performance_counters.state = FIFO::state::empty;

		const u64 event_flags = lv2_context ? lv2_context->unsent_gcm_events.exchange(0) : 0;

		if (Emu.IsStarting())
		{
			Emu.CallFromMainThread([]
			{
				Emu.RunPPU();
			});
		}

		// Wait for startup (TODO)
		while (!lv2_context || Emu.IsPausedOrReady())
		{
			do_context_management();

			// Execute backend-local tasks first
			do_local_task(performance_counters.state);

			// Update sub-units
			zcull_ctrl->update(this);

			if (is_stopped())
			{
				return;
			}

			cpu_wait({});
		}

		decide_rsx_context_queue(0, 0);

		performance_counters.state = FIFO::state::running;

		if (!ctrl)
		{
			// Find any context that can be run
			u32 ctx_id = umax;
			for_each_context([&](context* ctx)
			{
				if (ctx_id == umax && ctx->fifo.ctrl)
				{
					ctx_id = ctx->id();
				}
			});

			ensure(ctx_id != umax);
			bind_context(ctx_id);
		}

		fifo_ctrl = std::make_unique<::rsx::FIFO::FIFO_control>(this);
		fifo_ctrl->set_get(ctrl->get);

		resolution_scaling_config =
		{
			.scale_percent = static_cast<u16>(g_cfg.video.resolution_scale_percent),
			.min_scalable_dimension = static_cast<u16>(g_cfg.video.min_scalable_dimension),
		};

		m_display.on_thread_start();

		if (serialized)
		{
			fifo_ctrl->restore_state(restore_fifo_cmd, restore_fifo_count, restore_fifo_position);
		}

		// Resend events an lv2 event queue could not take when the previous session stopped.
		rsx::simple_array<context*> contexts;
		for_each_context([&](context* ctx)
		{
			contexts.push_back(ctx);
		});

		for (context* ctx : contexts)
		{
			if (!send_event(ctx, 0, ctx->fw.unsent_gcm_events.exchange(0), 0))
			{
				return;
			}
		}

		m_display.start_vblank_thread();

		struct join_vblank
		{
			display_engine& display;

			~join_vblank() noexcept
			{
				display.stop_vblank_thread();
			}

		} join_vblank_obj{ m_display };

		// Raise priority above other threads
		thread_ctrl::scoped_priority high_prio(+1);

		if (g_cfg.core.thread_scheduler != thread_scheduler_mode::os)
		{
			thread_ctrl::set_thread_affinity_mask(thread_ctrl::get_affinity_mask(thread_class::rsx));
		}

		if (auto manager = g_fxo->try_get<rsx::overlays::display_manager>())
		{
			manager->stop_audio();
		}

		while (!test_stopped())
		{
			// Wait for external pause events
			if (external_interrupt_lock)
			{
				wait_pause();

				if (!lv2_context)
				{
					return;
				}
			}

			// Note a possible rollback address
			if (sync_point_request && !m_ctx->in_begin_end)
			{
				restore_point = fifo_ctrl->get_pos();
				saved_fifo_ret = fifo_ret_addr;
				sync_point_request.release(false);
			}

			// Update sub-units every 64 cycles. The local handler is invoked for other functions externally on-demand anyway.
			// This avoids expensive calls to check timestamps which involves reading some values from TLS storage on windows.
			// If something is going on in the backend that requires an update, set the interrupt bit explicitly.
			if ((m_cycles_counter++ & 63) == 0 || eng_interrupt_mask)
			{
				do_context_management();

				// Execute backend-local tasks first
				do_local_task(performance_counters.state);

				// Give other contexts their turn
				if (m_context_count > 1) [[unlikely]]
				{
					schedule_contexts();
				}

				// Update other sub-units
				zcull_ctrl->update(this);

				if (auto host_dma_ctrl = m_renderer->host_dma_writer())
				{
					host_dma_ctrl->update();
				}
			}

			// Execute FIFO queue
			run_FIFO();
		}
	}

	void thread::on_exit()
	{
		if (m_surface_write_back_requested.exchange(false))
		{
			flush_guest_data();
		}

		// Retire the queued reports, then stop calling into the renderer's host queries
		zcull_ctrl->sync(this);
		zcull_ctrl->set_provider(nullptr);

		// Deregister violation handler
		g_access_violation_handler = nullptr;

		// Clear any pending flush requests to release threads
		std::this_thread::sleep_for(10ms);
		do_local_task(rsx::FIFO::state::lock_wait);

		g_fxo->get<rsx::dma_manager>().join();
		m_display.stop_vblank_thread();
		state += cpu_flag::exit;

		// Firmware first, then the window, then the renderer
		m_display_out.on_exit();
		release_backend_resources();
		m_renderer->on_shutdown();
	}

	void thread::reset_renderer(bool device_lost)
	{
		const std::string luid = m_renderer->configured_logical_id();
		rsx_log.warning("Replacing the renderer (%s -> %s)%s",
			m_renderer_info, 
			luid,
			device_lost ? " after a device loss" : "");

		// We actually need to pause the game temporarily. Creating a new renderer instance also does some setup like loading the shader cache.
		// To avoid the game carrying on in the background without the user being able to respond, just pause and unpause when done.
		const bool we_paused = Emu.Pause(false, false);

		// Offloader jobs can reference backend memory
		while (!g_fxo->get<rsx::dma_manager>().sync())
		{
			do_local_task(rsx::FIFO::state::lock_wait);
		}

		if (!device_lost)
		{
			// The device still works: finish any pending work
			if (m_ctx->cond_render.hw_cond_active)
			{
				end_conditional_rendering();
			}

			zcull_ctrl->sync(this);

			// The new renderer starts with empty caches
			flush_guest_data();
		}
		else
		{
			// The backend cannot be reached anymore. Its host conditional rendering is gone with it.
			m_ctx->cond_render.hw_cond_active = false;
		}

		// Queries still in flight complete as "always visible"
		zcull_ctrl->set_provider(nullptr);

		// Pending evaluations use the old backend's queries and cannot be handed to the new one. They pass as well.
		for_each_context([this](context* ctx)
		{
			if (ctx->cond_render.eval_pending())
				ctx->cond_render.set_eval_result(this, false);
		});

		release_backend_resources();
		m_renderer->on_shutdown();

		// NOTE: Do not hold the lock across the window or renderer setup. The window is replaced on the main thread.
		{
			std::lock_guard lock(m_renderer_lock);
			m_renderer.reset();
		}

		// Prep the game window for the incoming renderer.
		m_display_out.prepare_game_window(g_cfg.video.renderer);

		// Replace the renderer under lock
		auto renderer = make_render_backend(g_cfg.video.renderer, m_ctx, &m_display_out);
		{
			std::lock_guard lock(m_renderer_lock);
			m_renderer = std::move(renderer);
		}

		m_renderer_info = m_renderer->logical_id();
		m_renderer->on_init();
		create_backend_resources();

		// The new backend has seen nothing yet
		for_each_context([](context* ctx)
		{
			ctx->mark_all_dirty();
		});

		zcull_ctrl->set_provider(m_renderer->occlusion_queries());

		m_ctx->core.on_renderer_changed();

		rsx_log.success("Renderer replaced");

		if (we_paused)
		{
			Emu.Resume();
		}
	}

	void thread::create_backend_resources()
	{
		for_each_context_exclusive([this](context* ctx)
		{
			ctx->resources = m_renderer->create_context_resources(ctx);
		});
	}

	void thread::release_backend_resources()
	{
		for_each_context_exclusive([this](context* ctx)
		{
			release_context_resources(ctx);
		});
	}

	void thread::release_context_resources(context* ctx)
	{
		// NOTE: The caller holds m_renderer_lock
		if (!ctx->resources)
		{
			return;
		}

		m_renderer->on_release_context_resources(ctx);
		ctx->resources.reset();
	}

	void thread::lock_exclusive(shared_mutex& mutex)
	{
		if (!is_current_thread())
		{
			mutex.lock();
			return;
		}

		// RSX thread should still run management during lock wait to avoid deadlocks.
		while (!mutex.try_lock())
		{
			do_local_task(rsx::FIFO::state::lock_wait);
		}
	}

	context* thread::create_context(u32 id)
	{
		auto ctx = std::make_unique<context>(id, this);
		context* result = ctx.get();

		lock_exclusive(m_contexts_lock);
		const bool inserted = m_contexts.emplace(id, std::move(ctx)).second;
		m_context_count = ::size32(m_contexts);
		m_contexts_lock.unlock();

		ensure(inserted);

		rsx_log.notice("Created context 0x%x", id);
		return result;
	}

	void thread::destroy_context(u32 id)
	{
		// The primary context lives as long as the thread
		ensure(id != 0);

		// Check that id is valid and does not point to the current context
		context* ctx = ensure(find_context(id));
		ensure(ctx != m_ctx);

		// Its caches can still protect pages: release them while faults can still find the context.
		// NOTE: Do not do this under the context table lock. The release itself can fault on this thread.
		// flush_guest_data(ctx); // FIXME: This would require all contexts to flush their caches
		lock_exclusive(m_renderer_lock);
		release_context_resources(ctx);
		m_renderer_lock.unlock();

		lock_exclusive(m_contexts_lock);
		m_contexts.erase(id);
		m_context_count = ::size32(m_contexts);
		m_contexts_lock.unlock();

		rsx_log.notice("Destroyed context 0x%x", id);
	}

	void thread::bind_context(u32 id)
	{
		context* ctx = ensure(find_context(id));
		if (ctx == m_ctx)
		{
			return;
		}

		// A draw or a FIFO packet cannot span contexts
		ensure(!m_ctx || can_switch_context());

		// NOTE: RSX Idle time is device-level, not per-context
		const u64 now = get_system_time();

		if (m_ctx)
		{
			// Guest-visible GET catches up with the puller before the channel is put away
			if (fifo_ctrl && ctrl)
			{
				fifo_ctrl->sync_get();
			}

			if (performance_counters.state != FIFO::state::running)
			{
				performance_counters.idle_time += now - performance_counters.FIFO_idle_timestamp;
			}

			// Always stop conditional rendering when a context is getting swapped out
			if (m_ctx->cond_render.hw_cond_active)
			{
				end_conditional_rendering();
			}

			zcull_ctrl->on_context_switch(this);

			save_fifo_channel(m_ctx->fifo);
		}

		if (m_renderer)
		{
			if (!ctx->resources && is_initialized)
			{
				// Created by lv2 on another thread
				lock_exclusive(m_renderer_lock);
				ctx->resources = m_renderer->create_context_resources(ctx);
				m_renderer_lock.unlock();
			}

			m_renderer->bind_context(ctx);
		}

		m_ctx = ctx;
		load_fifo_channel(ctx->fifo);

		if (performance_counters.state != FIFO::state::running)
		{
			performance_counters.FIFO_idle_timestamp = now;
		}

		// The backend's bound state belonged to the previous context
		ctx->mark_all_dirty();

		// ZCULL runs on the incoming context's registers. Not created yet when the thread binds its first context.
		if (zcull_ctrl)
		{
			check_zcull_status(false);
		}
	}

	u64 thread::timestamp()
	{
		const u64 freq = sys_time_get_timebase_frequency();

		auto get_time_ns = [freq]()
		{
			const u64 t = get_timebased_time();
			return (t / freq * 1'000'000'000 + t % freq * 1'000'000'000 / freq);
		};

		const u64 t = get_time_ns();
		if (t != timestamp_ctrl)
		{
			timestamp_ctrl = t;
			timestamp_subvalue = 0;
			return t;
		}

		// Check if we passed the limit of what fixed increments is legal for
		// Wait for the next time value reported if we passed the limit
		if ((1'000'000'000 / freq) - timestamp_subvalue <= 2)
		{
			u64 now = get_time_ns();

			for (; t == now; now = get_time_ns())
			{
				utils::pause();
			}

			timestamp_ctrl = now;
			timestamp_subvalue = 0;
			return now;
		}

		timestamp_subvalue += 2;
		return t + timestamp_subvalue;
	}

	void thread::do_context_management()
	{
		// Check if we need to replace the backend.
		// NOTE: A draw spans several commands. The new backend would not have seen its start.
		if (!m_ctx->in_begin_end)
		{
			if (const bool device_lost = m_renderer->check_device_status() != device_status::ok;
				device_lost || m_renderer_switch_requested)
			{
				m_renderer_switch_requested = false;
				reset_renderer(device_lost);
			}
		}

		if (eng_interrupt_mask & rsx::context_free_interrupt)
		{
			// lv2 freed one of several contexts
			eng_interrupt_mask.clear(rsx::context_free_interrupt);
			free_stale_contexts();
		}

		// A guest flip queued by lv2 presents from its own context's display buffers
		if (const u32 id = m_display.pending_flip_context(); id != umax && id != m_ctx->id())
		{
			if (!find_context(id))
			{
				// Freed before it could present
				m_display.discard_pending_flip();
			}
			else if (can_switch_context())
			{
				bind_context(id);
			}
		}
	}

	void thread::do_local_task(FIFO::state state)
	{
		if (!m_renderer->on_local_task(state))
		{
			// The backend is busy and cannot service the rest of the task right now
			return;
		}

		eng_interrupt_mask.clear(rsx::backend_interrupt);

		// NOTE: This has to be executed immediately
		// Delaying this operation can cause desync due to the delay in firing the flip event
		m_display.handle_pending_flip();

		if (state != FIFO::state::lock_wait)
		{
			if (!m_ctx->in_begin_end &&
				m_surface_write_back_requested.exchange(false))
			{
				flush_guest_data();
			}

			if (!m_ctx->in_begin_end && atomic_storage<u32>::load(m_invalidated_memory_range.end) != 0)
			{
				std::lock_guard lock(m_mtx_task);

				if (m_invalidated_memory_range.valid())
				{
					handle_invalidated_memory_range();
				}
			}

			if (eng_interrupt_mask & rsx::dma_control_interrupt && !is_stopped())
			{
				// lv2 updates the DMA control of one context at a time
				for_each_context([&](context* ctx)
				{
					const u64 get_put = ctx->fw.new_get_put.exchange(u64{umax});

					if (get_put == umax)
					{
						return;
					}

					if (ctx == m_ctx)
					{
						vm::_ptr<atomic_be_t<u64>>(dma_address + ::offset32(&RsxDmaControl::put))->release(get_put);
						fifo_ctrl->set_get(static_cast<u32>(get_put));
						fifo_ctrl->abort();
						fifo_ret_addr = RSX_CALL_STACK_EMPTY;
						last_known_code_start = static_cast<u32>(get_put);
						sync_point_request.release(true);
						return;
					}

					// Not bound: its saved channel resumes from here
					auto& channel = ctx->fifo;
					vm::_ptr<atomic_be_t<u64>>(channel.dma_address + ::offset32(&RsxDmaControl::put))->release(get_put);
					channel.get = static_cast<u32>(get_put);
					channel.ret_addr = RSX_CALL_STACK_EMPTY;
					channel.restore_point = channel.get;
				});

				eng_interrupt_mask.clear(rsx::dma_control_interrupt);
			}
		}

		if (eng_interrupt_mask & rsx::pipe_flush_interrupt)
		{
			sync();
		}

		if (is_stopped())
		{
			std::lock_guard lock(m_mtx_task);

			m_invalidated_memory_range = utils::address_range32::start_end(0x2 << 28, constants::local_mem_base + lv2_rsx_process->local_mem_size - 1);
			handle_invalidated_memory_range();
		}

		if (state == FIFO::state::lock_wait)
		{
			// Critical check finished
			return;
		}

		if (m_overlay_manager)
		{
			const auto should_ignore = m_ctx->in_begin_end && state != FIFO::state::empty;
			if (m_display.has_flip_request(flip_request::native_ui) && !should_ignore && !is_stopped())
			{
				display_flip_info_t info{};
				info.buffer = m_ctx->current_display_buffer;
				m_display.flip(info);
			}
		}
	}

	std::array<u32, 4> thread::get_color_surface_addresses() const
	{
		return m_ctx->core.graph().get_color_surface_addresses();
	}

	u32 thread::get_zeta_surface_address() const
	{
		return m_ctx->core.graph().get_zeta_surface_address();
	}

	void thread::on_framebuffer_options_changed(u32 opt)
	{
		m_ctx->core.graph().on_framebuffer_options_changed(opt);

		if (m_graphics_state & rsx::rtt_config_dirty)
		{
			// Nothing to do
			return;
		}

		auto set_zeta_write_enabled = [&](bool state)
		{
			if (state == m_framebuffer_layout.zeta_write_enabled)
			{
				return;
			}

			if (m_graphics_state & rsx::zeta_address_is_cyclic)
			{
				m_graphics_state |= rsx::fragment_program_state_dirty;
			}
			m_framebuffer_layout.zeta_write_enabled = state;
		};

		auto evaluate_depth_buffer_state = [&]()
		{
			const bool zeta_write_en = (rsx::method_registers.depth_test_enabled() && rsx::method_registers.depth_write_enabled());
			set_zeta_write_enabled(zeta_write_en);
		};

		auto evaluate_stencil_buffer_state = [&]()
		{
			if (!m_framebuffer_layout.zeta_write_enabled &&
				rsx::method_registers.stencil_test_enabled() &&
				is_depth_stencil_format(m_framebuffer_layout.depth_format))
			{
				// Check if stencil data is modified
				auto mask = rsx::method_registers.stencil_mask();
				bool active_write_op = (rsx::method_registers.stencil_op_zpass() != rsx::stencil_op::keep ||
					rsx::method_registers.stencil_op_fail() != rsx::stencil_op::keep ||
					rsx::method_registers.stencil_op_zfail() != rsx::stencil_op::keep);

				if ((!mask || !active_write_op) && rsx::method_registers.two_sided_stencil_test_enabled())
				{
					mask |= rsx::method_registers.back_stencil_mask();
					active_write_op |= (rsx::method_registers.back_stencil_op_zpass() != rsx::stencil_op::keep ||
						rsx::method_registers.back_stencil_op_fail() != rsx::stencil_op::keep ||
						rsx::method_registers.back_stencil_op_zfail() != rsx::stencil_op::keep);
				}

				set_zeta_write_enabled(mask && active_write_op);
			}
		};

		auto evaluate_color_buffer_state = [&]() -> bool
		{
			const auto mrt_buffers = rsx::utility::get_rtt_indexes(m_framebuffer_layout.target);
			bool any_found = false;

			for (uint i = 0; i < mrt_buffers.size(); ++i)
			{
				if (REGS(m_ctx)->color_write_enabled(i))
				{
					const auto real_index = mrt_buffers[i];
					m_framebuffer_layout.color_write_enabled[real_index] = true;
					any_found = true;
				}
			}

			on_framebuffer_layout_updated();
			return any_found;
		};

		auto evaluate_depth_buffer_contested = [&]()
		{
			if (m_framebuffer_layout.zeta_address) [[likely]]
			{
				// Nothing to do, depth buffer already exists
				return false;
			}

			// Check if depth read/write is enabled
			if (m_framebuffer_layout.zeta_write_enabled ||
				rsx::method_registers.depth_test_enabled())
			{
				return true;
			}

			// Check if stencil read is enabled
			if (is_depth_stencil_format(m_framebuffer_layout.depth_format) &&
				rsx::method_registers.stencil_test_enabled())
			{
				return true;
			}

			return false;
		};

		switch (opt)
		{
		case NV4097_SET_DEPTH_TEST_ENABLE:
		case NV4097_SET_DEPTH_MASK:
		case NV4097_SET_DEPTH_FUNC:
		{
			evaluate_depth_buffer_state();

			if (m_graphics_state.test(rsx::rtt_config_contested) && evaluate_depth_buffer_contested())
			{
				m_graphics_state.set(rsx::rtt_config_dirty);
			}
			break;
		}
		case NV4097_SET_TWO_SIDED_STENCIL_TEST_ENABLE:
		case NV4097_SET_STENCIL_TEST_ENABLE:
		case NV4097_SET_STENCIL_MASK:
		case NV4097_SET_STENCIL_OP_ZPASS:
		case NV4097_SET_STENCIL_OP_FAIL:
		case NV4097_SET_STENCIL_OP_ZFAIL:
		case NV4097_SET_BACK_STENCIL_MASK:
		case NV4097_SET_BACK_STENCIL_OP_ZPASS:
		case NV4097_SET_BACK_STENCIL_OP_FAIL:
		case NV4097_SET_BACK_STENCIL_OP_ZFAIL:
		{
			// Stencil takes a back seat to depth buffer stuff
			evaluate_depth_buffer_state();

			if (!m_framebuffer_layout.zeta_write_enabled)
			{
				evaluate_stencil_buffer_state();
			}

			if (m_graphics_state.test(rsx::rtt_config_contested) && evaluate_depth_buffer_contested())
			{
				m_graphics_state.set(rsx::rtt_config_dirty);
			}
			break;
		}
		case NV4097_SET_COLOR_MASK:
		case NV4097_SET_COLOR_MASK_MRT:
		{
			if (!m_graphics_state.test(rsx::rtt_config_contested)) [[likely]]
			{
				// Update write masks and continue
				evaluate_color_buffer_state();
			}
			else
			{
				bool old_state = false;
				for (const auto& enabled : m_framebuffer_layout.color_write_enabled)
				{
					if (old_state = enabled; old_state) break;
				}

				const auto new_state = evaluate_color_buffer_state();
				if (!old_state && new_state)
				{
					// Color buffers now in use
					m_graphics_state.set(rsx::rtt_config_dirty);
				}
			}
			break;
		}
		default:
			rsx_log.fatal("Unhandled framebuffer option changed 0x%x", opt);
			break;
		}
	}

	void thread::on_framebuffer_layout_updated()
	{
		if (m_graphics_state.test(rsx::fragment_program_state_dirty))
		{
			return;
		}

		const auto target = REGS(m_ctx)->surface_color_target();
		if (rsx::utility::get_mrt_buffers_count(target) == current_fragment_program.mrt_buffers_count)
		{
			return;
		}

		m_graphics_state |= rsx::fragment_program_state_dirty;
	}

	bool thread::get_scissor(areau& region, bool clip_viewport)
	{
		if (!m_graphics_state.test(rsx::pipeline_state::scissor_config_state_dirty))
		{
			if (clip_viewport == m_graphics_state.test(rsx::pipeline_state::scissor_setup_clipped))
			{
				// Nothing to do
				return false;
			}
		}

		m_graphics_state.clear(rsx::pipeline_state::scissor_config_state_dirty | rsx::pipeline_state::scissor_setup_clipped);

		u16 x1, x2, y1, y2;

		u16 scissor_x = rsx::method_registers.scissor_origin_x();
		u16 scissor_w = rsx::method_registers.scissor_width();
		u16 scissor_y = rsx::method_registers.scissor_origin_y();
		u16 scissor_h = rsx::method_registers.scissor_height();

		if (clip_viewport)
		{
			u16 raster_x = rsx::method_registers.viewport_origin_x();
			u16 raster_w = rsx::method_registers.viewport_width();
			u16 raster_y = rsx::method_registers.viewport_origin_y();
			u16 raster_h = rsx::method_registers.viewport_height();

			// Get the minimum area between these two
			x1 = std::max(scissor_x, raster_x);
			y1 = std::max(scissor_y, raster_y);
			x2 = std::min(scissor_x + scissor_w, raster_x + raster_w);
			y2 = std::min(scissor_y + scissor_h, raster_y + raster_h);

			m_graphics_state |= rsx::pipeline_state::scissor_setup_clipped;
		}
		else
		{
			x1 = scissor_x;
			x2 = scissor_x + scissor_w;
			y1 = scissor_y;
			y2 = scissor_y + scissor_h;
		}

		if (x2 <= x1 ||
			y2 <= y1 ||
			x1 >= rsx::method_registers.window_clip_horizontal() ||
			y1 >= rsx::method_registers.window_clip_vertical())
		{
			m_graphics_state |= rsx::pipeline_state::scissor_setup_invalid;
			m_graphics_state.clear(rsx::rtt_config_valid);
			return false;
		}

		if (m_graphics_state & rsx::pipeline_state::scissor_setup_invalid)
		{
			m_graphics_state.clear(rsx::pipeline_state::scissor_setup_invalid);
			m_graphics_state.set(rsx::rtt_config_valid);
		}

		std::tie(region.x1, region.y1) = rsx::apply_resolution_scale<false>(resolution_scaling_config, x1, y1, m_framebuffer_layout.width, m_framebuffer_layout.height);
		std::tie(region.x2, region.y2) = rsx::apply_resolution_scale<true>(resolution_scaling_config, x2, y2, m_framebuffer_layout.width, m_framebuffer_layout.height);

		return true;
	}

	rsx::flags32_t thread::get_fragment_program_export_config()
	{
		u32 expected_ctrl = 0;

		// Programmable blending
		if (backend_config.supports_programmable_blending)
		{
			expected_ctrl = current_fragment_program.ctrl & RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING;

			if (m_graphics_state.test(rsx::pipeline_config_dirty))
			{
				evaluate_programmable_blending_state(m_ctx, expected_ctrl);
			}
		}

		// Resolve MSAA here if needed
		if (!!(expected_ctrl & RSX_SHADER_CONTROL_PROGRAMMABLE_BLENDING) &&
			REGS(m_ctx)->surface_antialias() != rsx::surface_antialiasing::center_1_sample &&
			backend_config.supports_hw_msaa)
		{
			expected_ctrl |= RSX_SHADER_CONTROL_ROP_MULTISAMPLED;
		}

		// Depth compare
		if (!g_cfg.video.emulate_depth_compare) [[ likely ]]
		{
			return expected_ctrl;
		}

		if (REGS(m_ctx)->current_draw_clause.classify_mode() != primitive_class::polygon)
		{
			return expected_ctrl;
		}

		if (m_framebuffer_layout.zeta_address &&
			REGS(m_ctx)->depth_test_enabled() &&
			REGS(m_ctx)->depth_func() == rsx::comparison_function::equal)
		{
			expected_ctrl |= RSX_SHADER_CONTROL_EMULATE_DEPTH_COMPARE;
		}

		// Resolve MSAA here if needed
		if ((expected_ctrl & (RSX_SHADER_CONTROL_EMULATE_DEPTH_COMPARE | RSX_SHADER_CONTROL_ROP_MULTISAMPLED)) == RSX_SHADER_CONTROL_EMULATE_DEPTH_COMPARE &&
			REGS(m_ctx)->surface_antialias() != rsx::surface_antialiasing::center_1_sample &&
			backend_config.supports_hw_msaa)
		{
			expected_ctrl |= RSX_SHADER_CONTROL_ROP_MULTISAMPLED;
		}

		return expected_ctrl;
	}

	void thread::prefetch_fragment_program()
	{
		if (!m_graphics_state.test(rsx::pipeline_state::fragment_program_ucode_dirty))
		{
			return;
		}

		m_graphics_state.clear(rsx::pipeline_state::fragment_program_ucode_dirty);

		// Request for update of fragment constants if the program block is invalidated
		m_graphics_state |= rsx::pipeline_state::fragment_constants_dirty;

		const auto [program_offset, program_location] = method_registers.shader_program_address();
		const auto prev_textures_reference_mask = current_fp_metadata.referenced_textures_mask;

		auto data_ptr = vm::base(rsx::get_address(program_offset, program_location));
		current_fp_metadata = program_hash_util::fragment_program_utils::analyse_fragment_program(data_ptr);

		current_fragment_program.data = (static_cast<u8*>(data_ptr) + current_fp_metadata.program_start_offset);
		current_fragment_program.offset = program_offset + current_fp_metadata.program_start_offset;
		current_fragment_program.ucode_length = current_fp_metadata.program_ucode_length;
		current_fragment_program.total_length = current_fp_metadata.program_ucode_length + current_fp_metadata.program_start_offset;
		current_fragment_program.texture_state.import(current_fp_texture_state, current_fp_metadata.referenced_textures_mask);
		current_fragment_program.valid = true;

		if (!m_graphics_state.test(rsx::pipeline_state::fragment_program_state_dirty))
		{
			// Verify current texture state is valid
			for (u32 textures_ref = current_fp_metadata.referenced_textures_mask, i = 0; textures_ref; textures_ref >>= 1, ++i)
			{
				if (!(textures_ref & 1)) continue;

				if (m_textures_dirty[i])
				{
					m_graphics_state |= rsx::pipeline_state::fragment_program_state_dirty;
					break;
				}
			}
		}

		if (!m_graphics_state.test(rsx::pipeline_state::fragment_program_state_dirty) &&
			(prev_textures_reference_mask != current_fp_metadata.referenced_textures_mask))
		{
			// If different textures are used, upload their coefficients.
			// The texture parameters transfer routine is optimized and only writes data for textures consumed by the ucode.
			m_graphics_state |= rsx::pipeline_state::fragment_texture_state_dirty;
		}
	}

	void thread::prefetch_vertex_program()
	{
		if (!m_graphics_state.test(rsx::pipeline_state::vertex_program_ucode_dirty))
		{
			return;
		}

		m_graphics_state.clear(rsx::pipeline_state::vertex_program_ucode_dirty);

		// Reload transform constants unconditionally for now
		m_graphics_state |= rsx::pipeline_state::transform_constants_dirty;

		const u32 transform_program_start = rsx::method_registers.transform_program_start();
		current_vertex_program.data.reserve(512 * 4);
		current_vertex_program.jump_table.clear();

		current_vp_metadata = program_hash_util::vertex_program_utils::analyse_vertex_program
		(
			method_registers.transform_program.data(),  // Input raw block
			transform_program_start,                    // Address of entry point
			current_vertex_program                      // [out] Program object
		);

		current_vertex_program.texture_state.import(current_vp_texture_state, current_vp_metadata.referenced_textures_mask);

		if (!m_graphics_state.test(rsx::pipeline_state::vertex_program_state_dirty))
		{
			// Verify current texture state is valid
			for (u32 textures_ref = current_vp_metadata.referenced_textures_mask, i = 0; textures_ref; textures_ref >>= 1, ++i)
			{
				if (!(textures_ref & 1)) continue;

				if (m_vertex_textures_dirty[i])
				{
					m_graphics_state |= rsx::pipeline_state::vertex_program_state_dirty;
					break;
				}
			}
		}
	}

	void thread::analyse_current_rsx_pipeline()
	{
		m_program_cache_hint.invalidate(m_graphics_state.load());

		if (u32 export_ctrl = get_fragment_program_export_config();
			(current_fragment_program.ctrl & fs_export_config_mask) != export_ctrl)
		{
			// Update control bits for immediate consumers
			current_fragment_program.ctrl &= ~fs_export_config_mask;
			current_fragment_program.ctrl |= export_ctrl;

			// Signal backend to reload pipeline
			m_graphics_state.set(rsx::pipeline_state::fragment_program_state_dirty);
		}

		prefetch_vertex_program();
		prefetch_fragment_program();
	}

	void thread::get_current_vertex_program(const std::array<std::unique_ptr<rsx::sampled_image_descriptor_base>, rsx::limits::vertex_textures_count>& sampler_descriptors)
	{
		if (m_graphics_state.test(rsx::pipeline_state::xform_instancing_state_dirty))
		{
			current_vertex_program.ctrl &= ~RSX_SHADER_CONTROL_INSTANCED_CONSTANTS;
			if (rsx::method_registers.current_draw_clause.is_trivial_instanced_draw)
			{
				current_vertex_program.ctrl |= RSX_SHADER_CONTROL_INSTANCED_CONSTANTS;
			}

			m_graphics_state.clear(rsx::pipeline_state::xform_instancing_state_dirty);

			// Emit invalidate here in case ucode is actually clean
			m_program_cache_hint.invalidate_vertex_program(current_vertex_program);
		}

		if (!m_graphics_state.test(rsx::pipeline_state::vertex_program_dirty))
		{
			return;
		}

		ensure(!m_graphics_state.test(rsx::pipeline_state::vertex_program_ucode_dirty));
		current_vertex_program.output_mask = rsx::method_registers.vertex_attrib_output_mask();

		current_vertex_program.ctrl &= ~RSX_SHADER_CONTROL_FLAT_SHADING;
		if (REGS(0)->shade_mode() == rsx::shading_mode::flat &&
			backend_config.supports_last_provoking_vertex)
		{
			current_vertex_program.ctrl |= RSX_SHADER_CONTROL_FLAT_SHADING;
		}

		for (u32 textures_ref = current_vp_metadata.referenced_textures_mask, i = 0; textures_ref; textures_ref >>= 1, ++i)
		{
			if (!(textures_ref & 1)) continue;

			const auto &tex = rsx::method_registers.vertex_textures[i];
			if (tex.enabled() && (current_vp_metadata.referenced_textures_mask & (1 << i)))
			{
				current_vp_texture_state.clear(i);
				current_vp_texture_state.set_dimension(sampler_descriptors[i]->image_type, i);

				if (backend_config.supports_hw_msaa &&
					sampler_descriptors[i]->samples > 1)
				{
					current_vp_texture_state.multisampled_textures |= (1 << i);
				}
			}
		}

		current_vertex_program.texture_state.import(current_vp_texture_state, current_vp_metadata.referenced_textures_mask);

		m_program_cache_hint.invalidate_vertex_program(current_vertex_program);
	}

	void thread::get_current_fragment_program(const std::array<std::unique_ptr<rsx::sampled_image_descriptor_base>, rsx::limits::fragment_textures_count>& sampler_descriptors)
	{
		if (!m_graphics_state.test(rsx::pipeline_state::fragment_program_dirty))
		{
			return;
		}

		ensure(!m_graphics_state.test(rsx::pipeline_state::fragment_program_ucode_dirty));

		m_graphics_state.clear(rsx::pipeline_state::fragment_program_dirty);

		current_fragment_program.ctrl &= fs_export_config_mask;
		current_fragment_program.ctrl |= REGS(m_ctx)->shader_control() & (CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS | CELL_GCM_SHADER_CONTROL_DEPTH_EXPORT | RSX_SHADER_CONTROL_USES_KIL);
		current_fragment_program.texcoord_control_mask = REGS(m_ctx)->texcoord_control_mask();
		current_fragment_program.two_sided_lighting = REGS(m_ctx)->two_side_light_en();
		current_fragment_program.mrt_buffers_count = rsx::utility::get_mrt_buffers_count(REGS(m_ctx)->surface_color_target());

		if (REGS(m_ctx)->shade_mode() == rsx::shading_mode::flat &&
			backend_config.supports_last_provoking_vertex)
		{
			current_fragment_program.ctrl |= RSX_SHADER_CONTROL_FLAT_SHADING;
		}

		if (REGS(m_ctx)->current_draw_clause.classify_mode() == primitive_class::polygon)
		{
			if (!backend_config.supports_normalized_barycentrics)
			{
				current_fragment_program.ctrl |= RSX_SHADER_CONTROL_ATTRIBUTE_INTERPOLATION;
			}

			if (REGS(m_ctx)->polygon_stipple_enabled())
			{
				current_fragment_program.ctrl |= RSX_SHADER_CONTROL_POLYGON_STIPPLE;
			}
		}
		else if (REGS(m_ctx)->point_sprite_enabled() &&
			REGS(m_ctx)->current_draw_clause.primitive == primitive_type::points)
		{
			// Set high word of the control mask to store point sprite control
			current_fragment_program.texcoord_control_mask |= u32(REGS(m_ctx)->point_sprite_control_mask()) << 16;
		}

		if (REGS(m_ctx)->alpha_test_enabled())
		{
			current_fragment_program.ctrl |= RSX_SHADER_CONTROL_ALPHA_TEST;
		}

		if (REGS(m_ctx)->msaa_alpha_to_coverage_enabled())
		{
			const bool is_multiple_samples = REGS(m_ctx)->surface_antialias() != rsx::surface_antialiasing::center_1_sample;
			if (!backend_config.supports_hw_a2c || (!is_multiple_samples && !backend_config.supports_hw_a2c_1spp))
			{
				// Emulation required
				current_fragment_program.ctrl |= RSX_SHADER_CONTROL_ALPHA_TO_COVERAGE;
			}
		}

		// Check if framebuffer is actually an XRGB format and not a WZYX format
		switch (REGS(m_ctx)->surface_color())
		{
		case rsx::surface_color_format::w16z16y16x16:
		case rsx::surface_color_format::w32z32y32x32:
		case rsx::surface_color_format::x32:
			// These behave very differently from "normal" formats.
			break;
		default:
			// Integer framebuffer formats. These can support sRGB output as well as some special rules for output quantization.
			current_fragment_program.ctrl |= RSX_SHADER_CONTROL_8BIT_FRAMEBUFFER;
			if (!(current_fragment_program.ctrl & CELL_GCM_SHADER_CONTROL_32_BITS_EXPORTS) && // Cannot output sRGB from 32-bit registers
				REGS(m_ctx)->framebuffer_srgb_enabled())
			{
				current_fragment_program.ctrl |= RSX_SHADER_CONTROL_SRGB_FRAMEBUFFER;
			}
			if (REGS(m_ctx)->surface_is_swizzle_remapped())
			{
				current_fragment_program.ctrl |= RSX_SHADER_CONTROL_ROP_OUTPUT_REMAP;
			}
			break;
		}

		const bool zeta_was_cyclic = m_graphics_state & rsx::zeta_address_is_cyclic;
		m_graphics_state.clear(rsx::zeta_address_is_cyclic);

		for (u32 textures_ref = current_fp_metadata.referenced_textures_mask, i = 0; textures_ref; textures_ref >>= 1, ++i)
		{
			if (!(textures_ref & 1)) continue;

			auto &tex = REGS(m_ctx)->fragment_textures[i];
			current_fp_texture_state.clear(i);

			if (!tex.enabled() || sampler_descriptors[i]->format_class == RSX_FORMAT_CLASS_UNDEFINED)
			{
				continue;
			}

			std::memcpy(
				current_fragment_program.texture_params[i].scale,
				sampler_descriptors[i]->texcoord_xform.scale,
				sizeof(sampler_descriptors[i]->texcoord_xform.scale) * 2); // Copy scale and bias together

			current_fragment_program.texture_params[i].remap = tex.remap();

			m_graphics_state |= rsx::pipeline_state::fragment_texture_state_dirty;

			u32 texture_control = 0;
			current_fp_texture_state.set_dimension(sampler_descriptors[i]->image_type, i);

			if (sampler_descriptors[i]->texcoord_xform.clamp)
			{
				std::memcpy(
					current_fragment_program.texture_params[i].clamp_min,
					sampler_descriptors[i]->texcoord_xform.clamp_min,
					sizeof(sampler_descriptors[i]->texcoord_xform.clamp_min) * 2); // Copy clamp_min and clamp_max together

				texture_control |= (1 << rsx::texture_control_bits::CLAMP_TEXCOORDS_BIT);
			}

			if (tex.alpha_kill_enabled())
			{
				//alphakill can be ignored unless a valid comparison function is set
				texture_control |= (1 << texture_control_bits::ALPHAKILL);
				current_fragment_program.ctrl |= RSX_SHADER_CONTROL_TEXTURE_ALPHA_KILL;
			}

			//const u32 texaddr = rsx::get_address(tex.offset(), tex.location());
			const u32 raw_format = tex.format();
			const u32 format = raw_format & ~(CELL_GCM_TEXTURE_LN | CELL_GCM_TEXTURE_UN);

			if (raw_format & CELL_GCM_TEXTURE_UN)
			{
				if (tex.min_filter() == rsx::texture_minify_filter::nearest ||
					tex.mag_filter() == rsx::texture_magnify_filter::nearest)
				{
					// Subpixel offset so that (X + bias) * scale will round correctly.
					// This is done to work around fdiv precision issues in some GPUs (NVIDIA)
					// We apply the simplification where (x + bias) * z = xz + zbias here.
					constexpr auto subpixel_bias = 0.01f;
					current_fragment_program.texture_params[i].bias[0] += (subpixel_bias * current_fragment_program.texture_params[i].scale[0]);
					current_fragment_program.texture_params[i].bias[1] += (subpixel_bias * current_fragment_program.texture_params[i].scale[1]);
					current_fragment_program.texture_params[i].bias[2] += (subpixel_bias * current_fragment_program.texture_params[i].scale[2]);
				}
			}

			if (backend_config.supports_hw_msaa && sampler_descriptors[i]->samples > 1)
			{
				current_fp_texture_state.multisampled_textures |= (1 << i);
				texture_control |= (static_cast<u32>(tex.zfunc()) << texture_control_bits::DEPTH_COMPARE_OP);
				texture_control |= (static_cast<u32>(tex.mag_filter() != rsx::texture_magnify_filter::nearest) << texture_control_bits::FILTERED_MAG);
				texture_control |= (static_cast<u32>(tex.min_filter() != rsx::texture_minify_filter::nearest) << texture_control_bits::FILTERED_MIN);
				texture_control |= (((tex.format() & CELL_GCM_TEXTURE_UN) >> 6) << texture_control_bits::UNNORMALIZED_COORDS);

				if (rsx::is_texcoord_wrapping_mode(tex.wrap_s()))
				{
					texture_control |= (1 << texture_control_bits::WRAP_S);
				}

				if (rsx::is_texcoord_wrapping_mode(tex.wrap_t()))
				{
					texture_control |= (1 << texture_control_bits::WRAP_T);
				}

				if (rsx::is_texcoord_wrapping_mode(tex.wrap_r()))
				{
					texture_control |= (1 << texture_control_bits::WRAP_R);
				}
			}

			if (sampler_descriptors[i]->format_class != RSX_FORMAT_CLASS_COLOR)
			{
				switch (sampler_descriptors[i]->format_class)
				{
				case RSX_FORMAT_CLASS_DEPTH16_FLOAT:
				case RSX_FORMAT_CLASS_DEPTH24_FLOAT_X8_PACK32:
					texture_control |= (1 << texture_control_bits::DEPTH_FLOAT);
					break;
				default:
					break;
				}

				switch (format)
				{
				case CELL_GCM_TEXTURE_A8R8G8B8:
				case CELL_GCM_TEXTURE_D8R8G8B8:
				{
					// Emulate bitcast in shader
					current_fp_texture_state.redirected_textures |= (1 << i);
					const auto float_en = (sampler_descriptors[i]->format_class == RSX_FORMAT_CLASS_DEPTH24_FLOAT_X8_PACK32)? 1 : 0;
					texture_control |= (float_en << texture_control_bits::DEPTH_FLOAT);
					break;
				}
				case CELL_GCM_TEXTURE_X16:
				{
					// A simple way to quickly read DEPTH16 data without shadow comparison
					break;
				}
				case CELL_GCM_TEXTURE_DEPTH16:
				case CELL_GCM_TEXTURE_DEPTH24_D8:
				case CELL_GCM_TEXTURE_DEPTH16_FLOAT:
				case CELL_GCM_TEXTURE_DEPTH24_D8_FLOAT:
				{
					// Natively supported Z formats with shadow comparison feature
					const auto compare_mode = tex.zfunc();
					if (!tex.alpha_kill_enabled() &&
						compare_mode < rsx::comparison_function::always &&
						compare_mode > rsx::comparison_function::never)
					{
						current_fp_texture_state.shadow_textures |= (1 << i);
					}
					break;
				}
				default:
					rsx_log.error("Depth texture bound to pipeline with unexpected format 0x%X", format);
				}

				if (sampler_descriptors[i]->is_cyclic_reference &&
					m_framebuffer_layout.zeta_address != 0 &&
					!g_cfg.video.strict_rendering_mode &&
					g_cfg.video.shader_precision != gpu_preset_level::low)
				{
					m_graphics_state |= rsx::zeta_address_is_cyclic;

					if (!(current_fragment_program.ctrl & (CELL_GCM_SHADER_CONTROL_DEPTH_EXPORT | RSX_SHADER_CONTROL_META_USES_DISCARD | RSX_SHADER_CONTROL_EMULATE_DEPTH_COMPARE)) &&
						m_framebuffer_layout.zeta_write_enabled)
					{
						current_fragment_program.ctrl |= RSX_SHADER_CONTROL_DISABLE_EARLY_Z;
					}
				}
			}
			else if (!backend_config.supports_hw_renormalization /* &&
				tex.min_filter() == rsx::texture_minify_filter::nearest &&
				tex.mag_filter() == rsx::texture_magnify_filter::nearest*/)
			{
				// FIXME: This check should only apply to point-sampled textures. However, it severely regresses some games (id tech 5).
				// This is because even when filtering is active, the error from the PS3 texture expansion still applies.
				// A proper fix is to expand these formats into BGRA8 when high texture precision is required. That requires different GUI settings and inflation shaders, so it will be handled separately.

				switch (format)
				{
				case CELL_GCM_TEXTURE_A1R5G5B5:
				case CELL_GCM_TEXTURE_A4R4G4B4:
				case CELL_GCM_TEXTURE_D1R5G5B5:
				case CELL_GCM_TEXTURE_R5G5B5A1:
				case CELL_GCM_TEXTURE_R5G6B5:
				case CELL_GCM_TEXTURE_R6G5B5:
					texture_control |= (1 << texture_control_bits::RENORMALIZE);
					current_fragment_program.ctrl |= RSX_SHADER_CONTROL_TEXTURE_FORMAT_CONVERT;
					break;
				default:
					break;
				}
			}

			if (const auto& format_ex = sampler_descriptors[i]->format_ex; format_ex.features != 0)
			{
				texture_control |= format_ex.texel_remap_control;
				texture_control |= format_ex.features << texture_control_bits::FORMAT_FEATURES_OFFSET;

				if (format_ex.texel_remap_control)
				{
					current_fragment_program.ctrl |= RSX_SHADER_CONTROL_TEXTURE_FORMAT_CONVERT;
				}

				if (current_fp_metadata.bx2_texture_reads_mask)
				{
					current_fragment_program.ctrl |= RSX_SHADER_CONTROL_TEXTURE_FORMAT_CONVERT;

					const u32 remap_hi = tex.decoded_remap().shuffle_mask_bits(0xFu);
					current_fragment_program.texture_params[i].remap &= ~(0xFu << 16u);
					current_fragment_program.texture_params[i].remap |= (remap_hi << 16u);
				}
			}

			current_fragment_program.texture_params[i].control = texture_control;
		}

		// Update texture configuration
		current_fragment_program.texture_state.import(current_fp_texture_state, current_fp_metadata.referenced_textures_mask);

		//Sanity checks
		if (current_fragment_program.ctrl & CELL_GCM_SHADER_CONTROL_DEPTH_EXPORT)
		{
			//Check that the depth stage is not disabled
			if (!REGS(m_ctx)->depth_test_enabled())
			{
				rsx_log.trace("FS exports depth component but depth test is disabled (INVALID_OPERATION)");
			}
		}

		m_program_cache_hint.invalidate_fragment_program(current_fragment_program);

		if (zeta_was_cyclic && zeta_was_cyclic != m_graphics_state.test(rsx::zeta_address_is_cyclic))
		{
			// Forced "fall-out" barrier. This is a special case for Z buffers because they can be cyclic without writes.
			// That condition can cause early-Z in a later call to introduce data hazard in previous cyclic draws.
			m_graphics_state |= rsx::zeta_address_cyclic_barrier;
		}
	}

	bool thread::invalidate_fragment_program(u32 dst_dma, u32 dst_offset, u32 size)
	{
		return m_ctx->core.graph().invalidate_fragment_program(dst_dma, dst_offset, size);
	}

	void thread::reset()
	{
		REGS(m_ctx)->reset();
		check_zcull_status(false);
		nv4097::set_render_mode(m_ctx, 0, REGS(m_ctx)->registers[NV4097_SET_RENDER_ENABLE]);
		m_ctx->graphics_state |= pipeline_state::all_dirty;
		m_ctx->draw_state.pending.set(draw_state_t::group::all);
	}

	void thread::init_context(context* ctx, u32 ctrlAddress)
	{
		auto& channel = ctx->fifo;
		channel.dma_address = ctrlAddress;
		channel.ctrl = vm::_ptr<RsxDmaControl>(ctrlAddress);
		channel.ret_addr = RSX_CALL_STACK_EMPTY;

		if (ctx == m_ctx)
		{
			dma_address = channel.dma_address;
			ctrl = channel.ctrl;
			fifo_ret_addr = channel.ret_addr;
		}

		std::memset(ctx->display_buffers, 0, sizeof(ctx->display_buffers));
	}

	void thread::start_device()
	{
		m_display.set_flip_status(CELL_GCM_DISPLAY_FLIP_STATUS_DONE);
		vm::write32(device_addr + 0x30, 1);
	}

	void thread::free_context(u32 id)
	{
		ensure(!is_current_thread());

		ensure(find_context(id))->fw.free_requested = true;
		eng_interrupt_mask |= rsx::context_free_interrupt;

		while (find_context(id) && !is_stopped())
		{
			thread_ctrl::wait_for(100);
		}
	}

	void thread::flush_guest_data(context* ctx)
	{
		// FIXME: This isn't quite right. We're supposed to request a surface cache global flush
		m_renderer->on_invalidate_memory_range(ctx, utils::address_range32::start_end(0, umax), invalidation_cause::read);
	}

	void thread::flush_guest_data()
	{
		// GLobal flush. Should only be triggered by the main RSX thread.
		ensure(is_current_thread());

		rsx::simple_array<context*> contexts;
		for_each_context([&](context* ctx)
		{
			contexts.push_back(ctx);
		});

		for (context* ctx : contexts)
		{
			flush_guest_data(ctx);
		}
	}

	void thread::free_stale_contexts()
	{
		rsx::simple_array<u32> freed;

		for_each_context([&](context* ctx)
		{
			if (ctx->fw.free_requested)
			{
				freed.push_back(ctx->id());
			}
		});

		for (const u32 id : freed)
		{
			if (m_ctx->id() == id)
			{
				// Its FIFO goes away mid-stream: drop the packet and any open draw
				if (fifo_ctrl)
				{
					fifo_ctrl->abort();
				}

				if (std::exchange(m_ctx->in_begin_end, false) &&
					!REGS(m_ctx)->current_draw_clause.empty())
				{
					discard_draw();
				}

				// Another context with a FIFO channel, otherwise RSX's own
				u32 next = 0;
				for_each_context([&](context* other)
				{
					if (!next && other->id() != id && other->fifo.ctrl && !other->fw.free_requested)
					{
						next = other->id();
					}
				});

				bind_context(next);
			}

			destroy_context(id);
		}
	}

	void thread::check_zcull_status(bool framebuffer_swap)
	{
		const bool zcull_rendering_enabled = !!REGS(m_ctx)->registers[NV4097_SET_ZCULL_EN];
		const bool zcull_stats_enabled = !!REGS(m_ctx)->registers[NV4097_SET_ZCULL_STATS_ENABLE];
		const bool zcull_pixel_cnt_enabled = !!REGS(m_ctx)->registers[NV4097_SET_ZPASS_PIXEL_COUNT_ENABLE];

		if (framebuffer_swap)
		{
			m_ctx->fb.zcull_surface_active = false;
			const u32 zeta_address = m_ctx->fb.depth_surface_info.address;

			if (zeta_address)
			{
				// Find zeta address in bound zculls
				for (const auto& zcull : zculls)
				{
					if (zcull.bound &&
						rsx::to_surface_depth_format(zcull.zFormat) == m_ctx->fb.depth_surface_info.depth_format &&
						rsx::to_surface_antialiasing(zcull.aaFormat) == REGS(m_ctx)->surface_antialias())
					{
						const u32 rsx_address = rsx::get_address(m_ctx, zcull.offset, CELL_GCM_LOCATION_LOCAL);
						if (rsx_address == zeta_address)
						{
							m_ctx->fb.zcull_surface_active = true;
							break;
						}
					}
				}
			}
		}

		zcull_ctrl->set_enabled(this, zcull_rendering_enabled);
		zcull_ctrl->set_status(this, m_ctx->fb.zcull_surface_active, zcull_pixel_cnt_enabled, zcull_stats_enabled);
	}

	void thread::clear_zcull_stats(u32 type)
	{
		zcull_ctrl->clear(this, type);
	}

	void thread::get_zcull_stats(u32 type, vm::addr_t sink)
	{
		u32 value = 0;
		if (!g_cfg.video.disable_zcull_queries)
		{
			switch (type)
			{
			case CELL_GCM_ZPASS_PIXEL_CNT:
			case CELL_GCM_ZCULL_STATS:
			case CELL_GCM_ZCULL_STATS1:
			case CELL_GCM_ZCULL_STATS2:
			case CELL_GCM_ZCULL_STATS3:
			{
				zcull_ctrl->read_report(this, sink, type);
				return;
			}
			default:
				rsx_log.error("Unknown zcull stat type %d", type);
				break;
			}
		}

		rsx::reservation_lock<true> lock(sink, 16);
		vm::_ptr<atomic_t<CellGcmReportData>>(sink)->store({timestamp(), value, 0});
	}

	u32 thread::copy_zcull_stats(u32 memory_range_start, u32 memory_range, u32 destination)
	{
		return zcull_ctrl->copy_reports_to(memory_range_start, memory_range, destination);
	}

	void thread::enable_conditional_rendering(vm::addr_t ref)
	{
		m_ctx->cond_render.enable_conditional_render(this, ref);

		auto result = zcull_ctrl->find_query(ref, true);
		if (result.found)
		{
			if (!result.queries.empty())
			{
				m_ctx->cond_render.set_eval_sources(result.queries);
				sync_hint(FIFO::interrupt_hint::conditional_render_eval, { .query = m_ctx->cond_render.eval_sources.front(), .address = ref });
			}
			else
			{
				bool failed = (result.raw_zpass_result == 0);
				m_ctx->cond_render.set_eval_result(this, failed);
			}
		}
		else
		{
			m_ctx->cond_render.eval_result(this);
		}
	}

	void thread::disable_conditional_rendering()
	{
		m_ctx->cond_render.disable_conditional_render(this);
	}

	void thread::begin_conditional_rendering(const std::vector<reports::occlusion_query_info*>& sources)
	{
		m_renderer->on_begin_conditional_rendering(sources);

		m_ctx->cond_render.hw_cond_active = true;
		m_ctx->cond_render.eval_sources.clear();
	}

	void thread::end_conditional_rendering()
	{
		m_renderer->on_end_conditional_rendering();

		m_ctx->cond_render.hw_cond_active = false;
	}

	void thread::sync()
	{
		eng_interrupt_mask.clear(rsx::pipe_flush_interrupt);

		mm_flush();

		if (zcull_ctrl->has_pending())
		{
			zcull_ctrl->sync(this);
		}

		// Fragment constants may have been updated
		m_ctx->graphics_state |= rsx::pipeline_state::fragment_constants_dirty;

		// DMA sync; if you need this, don't use MTRSX
		// g_fxo->get<rsx::dma_manager>().sync();

		//TODO: On sync every sub-unit should finish any pending tasks
		//Might cause zcull lockup due to zombie 'unclaimed reports' which are not forcefully removed currently
		//ensure(async_tasks_pending.load() == 0);
	}

	void thread::sync_hint(FIFO::interrupt_hint hint, rsx::reports::sync_hint_payload_t payload)
	{
		zcull_ctrl->on_sync_hint(payload);
		m_renderer->on_sync_hint(hint, payload);
	}

	bool thread::is_fifo_idle(const context* ctx) const
	{
		const auto channel = ctx->fifo.ctrl;
		return !channel || channel->get == (channel->put & ~3);
	}

	void thread::flush_fifo()
	{
		fifo_ctrl->invalidate_cache();
		fifo_ctrl->fetch_u32(fifo_ctrl->get_pos());
	}

	std::pair<u32, u32> thread::try_get_pc_of_x_cmds_backwards(s32 count, u32 get) const
	{
		if (!ctrl || state & cpu_flag::exit)
		{
			return {0, umax};
		}

		if (!count)
		{
			return {0, get};
		}

		u32 true_get = ctrl->get;
		u32 start = last_known_code_start;

		RSXDisAsm disasm(cpu_disasm_mode::survey_cmd_size, lv2_context_id, 0, this);

		std::vector<u32> pcs_of_valid_cmds;

		if (get > start)
		{
			pcs_of_valid_cmds.reserve(std::min<u32>((get - start) / 16, 0x4000)); // Rough estimation of final array size
		}

		auto probe_code_region = [&](u32 probe_start) -> std::pair<u32, u32>
		{
			if (probe_start > get)
			{
				return {0, get};
			}

			pcs_of_valid_cmds.clear();
			pcs_of_valid_cmds.push_back(probe_start);

			usz index_of_get = umax;
			usz until = umax;

			while (pcs_of_valid_cmds.size() < until)
			{
				if (u32 advance = disasm.disasm(pcs_of_valid_cmds.back()))
				{
					pcs_of_valid_cmds.push_back(utils::add_saturate<u32>(pcs_of_valid_cmds.back(), advance));
				}
				else
				{
					break;
				}

				if (index_of_get == umax && pcs_of_valid_cmds.back() >= get)
				{
					index_of_get = pcs_of_valid_cmds.size() - 1;
					until = index_of_get + 1;

					if (count < 0 && pcs_of_valid_cmds.back() == get)
					{
						until -= count;
					}
				}
			}

			if (index_of_get == umax || pcs_of_valid_cmds[index_of_get] != get)
			{
				return {0, get};
			}

			if (count < 0)
			{
				const u32 found_cmds_count = static_cast<u32>(std::min<s64>(-count, pcs_of_valid_cmds.size() - 1LL - index_of_get));

				return {found_cmds_count, pcs_of_valid_cmds[index_of_get + found_cmds_count]};
			}

			const u32 found_cmds_count = std::min<u32>(count, ::size32(pcs_of_valid_cmds) - 1);

			return {found_cmds_count, *(pcs_of_valid_cmds.end() - 1 - found_cmds_count)};
		};

		auto pair = probe_code_region(start);

		if (!pair.first)
		{
			pair = probe_code_region(true_get);
		}

		return pair;
	}

	void thread::recover_fifo(std::source_location src_loc)
	{
		bool kill_itself = g_cfg.core.rsx_fifo_accuracy == rsx_fifo_mode::as_ps3;

		const u64 current_time = get_system_time();

		if (recovered_fifo_cmds_history.size() == 20u)
		{
			const auto cmd_info = recovered_fifo_cmds_history.front();

			// Check timestamp of last tracked cmd
			// Shorten the range of forbidden difference if driver wake-up delay is used
			if (current_time - cmd_info.timestamp < 2'000'000u - std::min<u32>(g_cfg.video.driver_wakeup_delay * 700, 1'400'000))
			{
				// Probably hopeless
				kill_itself = true;
			}

			// Erase the last command from history, keep the size of the queue the same
			recovered_fifo_cmds_history.pop();
		}

		if (kill_itself)
		{
			fmt::throw_exception("Dead FIFO commands queue state has been detected!"
				"\nTry increasing \"Driver Wake-Up Delay\" setting or setting \"RSX FIFO Accuracy\" to \"%s\", both in Advanced settings. Called from %s", std::min<rsx_fifo_mode>(rsx_fifo_mode{static_cast<u32>(g_cfg.core.rsx_fifo_accuracy.get()) + 1}, rsx_fifo_mode::atomic_ordered), src_loc);
		}

		// Error. Should reset the queue
		fifo_ctrl->set_get(restore_point);
		fifo_ret_addr = saved_fifo_ret;
		std::this_thread::sleep_for(2ms);
		fifo_ctrl->abort();

		if (std::exchange(m_ctx->in_begin_end, false) && !REGS(m_ctx)->current_draw_clause.empty())
		{
			discard_draw();
		}

		recovered_fifo_cmds_history.push({fifo_ctrl->last_cmd(), current_time});
	}

	void thread::dump_misc(std::string& ret, std::any& /*custom_data*/) const
	{
		const auto ctx = idm::get_unlocked<lv2_rsx_context>(idm::id_index(lv2_context_id, nullptr));

		fmt::append(ret, "RSX[0x%x]; State: %s, Process: 0x%x\n", lv2_context_id, state.load(), ctx ? ctx->belonging_process : 0);

		const auto flags = +state;

		if (is_paused(flags) && flags & cpu_flag::wait)
		{
			fmt::append(ret, "\nFragment Program Hash: %X.fp", m_ctx->program.fragment_program.get_data() ? program_hash_util::fragment_program_utils::get_fragment_program_ucode_hash(m_ctx->program.fragment_program) : 0);
			fmt::append(ret, "\nVertex Program Hash: %X.vp", m_ctx->program.vertex_program.data.empty() ? 0 : program_hash_util::vertex_program_utils::get_vertex_program_ucode_hash(m_ctx->program.vertex_program));
		}
		else
		{
			fmt::append(ret, "\n");
		}
	}

	std::vector<std::pair<u32, u32>> thread::dump_callstack_list() const
	{
		std::vector<std::pair<u32, u32>> result;

		if (u32 addr = fifo_ret_addr; addr != RSX_CALL_STACK_EMPTY)
		{
			result.emplace_back(addr, 0);
		}

		return result;
	}

	void thread::fifo_wake_delay(u64 div)
	{
		// TODO: Nanoseconds accuracy
		u64 remaining = g_cfg.video.driver_wakeup_delay;

		if (!remaining)
		{
			return;
		}

		// Some cases do not need full delay
		remaining = utils::aligned_div(remaining, div);
		const u64 until = get_system_time() + remaining;

		while (true)
		{
#ifdef __linux__
			// NOTE: Assumption that timer initialization has succeeded
			constexpr u64 host_min_quantum = 10;
#else
			// Host scheduler quantum for windows (worst case)
			// NOTE: On ps3 this function has very high accuracy
			constexpr u64 host_min_quantum = 500;
#endif
			if (remaining >= host_min_quantum)
			{
#ifdef __linux__
				thread_ctrl::wait_for(remaining, false);
#else
				// Wait on multiple of min quantum for large durations to avoid overloading low thread cpus
				thread_ctrl::wait_for(remaining - (remaining % host_min_quantum), false);
#endif
			}
			// TODO: Determine best value for yield delay
			else if (remaining >= host_min_quantum / 2)
			{
				std::this_thread::yield();
			}
			else
			{
				busy_wait(100);
			}

			const u64 current = get_system_time();

			if (current >= until)
			{
				break;
			}

			remaining = until - current;
		}
	}

	u32 thread::get_fifo_cmd() const
	{
		// Last fifo cmd for logging and utility
		return fifo_ctrl->last_cmd();
	}

	void invalid_method(context*, u32, u32);

	void thread::dump_regs(std::string& result, std::any& /*custom_data*/) const
	{
		if (ctrl && fifo_ctrl)
		{
			fmt::append(result, "FIFO: EXEC=0x%x, GET=0x%07x, PUT=0x%07x, REF=0x%08x\n", fifo_ctrl->get_pos(), +ctrl->get, +ctrl->put, +ctrl->ref);
			fmt::append(result, "FIFO: RET-ADDR=0x%x, Code=0x%x, Jump=0x%x\n", fifo_ret_addr, last_known_code_start, last_code_jump);
			fmt::append(result, "FIFO: Semaphore Acquire: pos=0x%x, address=0x%x\n", last_sema_cmd, last_sema_addr);
		}

		for (u32 i = 0; i < 1 << 14; i++)
		{
			if (rsx::methods[i] == &invalid_method)
			{
				continue;
			}

			switch (i)
			{
			case NV4097_NO_OPERATION:
			case NV4097_INVALIDATE_L2:
			case NV4097_INVALIDATE_VERTEX_FILE:
			case NV4097_INVALIDATE_VERTEX_CACHE_FILE:
			case NV4097_INVALIDATE_ZCULL:
			case NV4097_WAIT_FOR_IDLE:
			case NV4097_PM_TRIGGER:
			case NV4097_ZCULL_SYNC:
				continue;

			case NV308A_COLOR:
			{
				i = NV3089_SET_OBJECT;
				continue;
			}
			default:
			{
				break;
			}
			}

			fmt::append(result, "[%04x] ", i);
			ensure(rsx::get_pretty_printing_function(i))(result, i, REGS(m_ctx)->registers[i]);
			result += '\n';
		}
	}

	flags32_t thread::read_barrier(u32 memory_address, u32 memory_range, bool unconditional)
	{
		flags32_t zcull_flags = (unconditional)? reports::sync_none : reports::sync_defer_copy;
		return zcull_ctrl->read_barrier(this, memory_address, memory_range, zcull_flags);
	}

	void thread::notify_zcull_info_changed()
	{
		check_zcull_status(false);
	}

	void thread::on_notify_memory_mapped(u32 address, u32 size)
	{
		// In the case where an unmap is followed shortly after by a remap of the same address space
		// we must block until RSX has invalidated the memory
		// or lock m_mtx_task and do it ourselves

		if (!lv2_context)
			return;

		reader_lock lock(m_mtx_task);

		const auto map_range = address_range32::start_length(address, size);

		if (!m_invalidated_memory_range.valid())
			return;

		if (m_invalidated_memory_range.overlaps(map_range))
		{
			lock.upgrade();
			handle_invalidated_memory_range();
		}
	}

	void thread::on_notify_pre_memory_unmapped(u32 address, u32 size, std::vector<std::pair<u64, u64>>& event_data)
	{
		// Always flush MM if memory mapping is going to change.
		rsx::mm_flush();

		if (address < rsx::constants::local_mem_base)
		{
			const auto rsx_context = get_rsx_process_context();

			if (!rsx_context)
			{
				return;
			}

			auto& iomap_tbl = rsx_context->iomap_table;

			// Each bit represents io entry to be unmapped
			u64 unmap_status[512 / 64]{};

			for (u32 ea = address >> 20, end = ea + (size >> 20); ea < end; ea++)
			{
				const u32 io = std::rotl<u32>(iomap_tbl.io[ea], 32 - 20);

				if (io + 1)
				{
					unmap_status[io / 64] |= 1ull << (io & 63);
					iomap_tbl.io[ea].release(-1);
					iomap_tbl.ea[io].release(-1);
				}
			}

			auto& cfg = g_fxo->get<gcm_config>();

			std::optional<std::unique_lock<shared_mutex>> hle_lock;

			for (u32 i = 0; i < std::size(unmap_status); i++)
			{
				// TODO: Check order when sending multiple events
				if (u64 to_unmap = unmap_status[i])
				{
					if (isHLE)
					{
						if (!hle_lock)
						{
							hle_lock = std::unique_lock{cfg.gcmio_mutex};
						}

						int bit = 0;

						while (to_unmap)
						{
							bit = (std::countr_zero<u64>(std::rotl<u64>(to_unmap, 0 - bit)) + bit);
							to_unmap &= ~(1ull << bit);

							constexpr u16 null_entry = 0xFFFF;
							const u32 ea = std::exchange(cfg.offsetTable.eaAddress[(i * 64 + bit)], null_entry);

							if (ea < (rsx::constants::local_mem_base >> 20))
							{
								cfg.offsetTable.ioAddress[ea] = null_entry;
							}
						}

						continue;
					}

					// Each 64 entries are grouped by a bit
					const u64 io_event = SYS_RSX_EVENT_UNMAPPED_BASE << i;
					event_data.emplace_back(io_event, to_unmap);
				}
			}

			if (hle_lock)
			{
				hle_lock->unlock();
			}

			// Pause RSX thread momentarily to handle unmapping
			eng_lock elock(this);

			// Queue up memory invalidation
			std::lock_guard lock(m_mtx_task);
			const bool existing_range_valid = m_invalidated_memory_range.valid();
			const auto unmap_range = address_range32::start_length(address, size);

			if (existing_range_valid && m_invalidated_memory_range.touches(unmap_range))
			{
				// Merge range-to-invalidate in case of consecutive unmaps
				m_invalidated_memory_range.set_min_max(unmap_range);
			}
			else
			{
				if (existing_range_valid)
				{
					// We can only delay consecutive unmaps.
					// Otherwise, to avoid VirtualProtect failures, we need to do the invalidation here
					handle_invalidated_memory_range();
				}

				m_invalidated_memory_range = unmap_range;
			}

			eng_interrupt_mask |= rsx::memory_config_interrupt;
		}
	}

	void thread::on_notify_post_memory_unmapped(u64 event_data1, u64 event_data2)
	{
		if (!isHLE)
		{
			// Every lv2 context sees IO unmaps
			for_each_context([&](context* ctx)
			{
				send_event(ctx, 0, event_data1, event_data2);
			});
		}
	}

	// NOTE: m_mtx_task lock must be acquired before calling this method
	void thread::handle_invalidated_memory_range()
	{
		AUDIT(!m_mtx_task.is_free());
		eng_interrupt_mask.clear(rsx::memory_config_interrupt);

		if (!m_invalidated_memory_range.valid())
		{
			return;
		}

		if (is_stopped())
		{
			// We only need to commit host-resident memory to the guest in case of savestates or captures.
			for_each_context([this](context* ctx)
			{
				m_renderer->on_invalidate_memory_range(ctx, m_invalidated_memory_range, rsx::invalidation_cause::read);
			});
		}

		// Host sync
		rsx::mm_flush();

		for_each_context([this](context* ctx)
		{
			m_renderer->on_invalidate_memory_range(ctx, m_invalidated_memory_range, rsx::invalidation_cause::unmap);
		});

		m_renderer->on_unmap_memory_range(m_invalidated_memory_range);
		m_invalidated_memory_range.invalidate();
	}

	void thread::renderctl(u32 request_code, void* args)
	{
		switch (request_code)
		{
		case rsx::mm_backend_ctrl::cmd_mm_flush:
			rsx::mm_flush();
			break;
		default:
			if (!m_renderer->on_renderctl(request_code, args))
			{
				fmt::throw_exception("Unknown backend request: 0x%x", request_code);
			}
		}
	}

	//Pause/cont wrappers for FIFO ctrl. Never call this from rsx thread itself!
	void thread::pause()
	{
		external_interrupt_lock++;

		while (!external_interrupt_ack && !is_stopped())
		{
			utils::pause();
		}
	}

	void thread::unpause()
	{
		// TODO: Clean this shit up
		external_interrupt_lock--;
	}

	void thread::wait_pause()
	{
		do
		{
			if (g_cfg.video.multithreaded_rsx)
			{
				g_fxo->get<rsx::dma_manager>().sync();
			}

			external_interrupt_ack.store(true);

			while (external_interrupt_lock && (cpu_flag::ret - state))
			{
				// TODO: Investigate non busy-spinning method
				utils::pause();
			}

			external_interrupt_ack.store(false);
		}
		while (external_interrupt_lock && (cpu_flag::ret - state));

		if (!lv2_context)
		{
			decide_rsx_context_queue(0, 0);
		}
	}

	u32 thread::get_load()
	{
		// Average load over around 30 frames
		if (!performance_counters.last_update_timestamp || performance_counters.sampled_frames > 30)
		{
			const auto timestamp = get_system_time();
			const auto idle = performance_counters.idle_time.load();
			const auto elapsed = timestamp - performance_counters.last_update_timestamp;

			if (elapsed > idle)
				performance_counters.approximate_load = static_cast<u32>((elapsed - idle) * 100 / elapsed);
			else
				performance_counters.approximate_load = 0u;

			performance_counters.idle_time = 0;
			performance_counters.sampled_frames = 0;
			performance_counters.last_update_timestamp = timestamp;
		}

		return performance_counters.approximate_load;
	}

	void thread::on_frame_end(context* ctx, u32 buffer, bool forced)
	{
		bool pause_emulator = false;

		// MM sync. This is a pre-emptive operation, so we can use a deferred request.
		rsx::mm_flush_lazy();

		// Marks the end of a frame scope GPU-side
		if (g_user_asked_for_frame_capture.exchange(false) && !capture_current_frame)
		{
			// The capture reads guest memory
			request_guest_write_back();

			capture_current_frame = true;
			frame_debug.reset();
			frame_capture.reset(*REGS(m_ctx));

			// random number just to jumpstart the size
			frame_capture.replay_commands.reserve(8000);

			// capture first tile state with nop cmd
			rsx::frame_capture_data::replay_command replay_cmd;
			replay_cmd.rsx_command = std::make_pair(NV4097_NO_OPERATION, 0);
			frame_capture.replay_commands.push_back(std::move(replay_cmd));
			capture::capture_display_tile_state(this, frame_capture.replay_commands.back());
		}
		else if (capture_current_frame)
		{
			capture_current_frame = false;

			const std::string file_path = fs::get_config_dir() + "captures/" + (Emu.GetTitleID().empty() ? Emu.GetTitle() : Emu.GetTitleID()) + "_" + date_time::current_time_narrow() + "_capture.rrc.gz";

			fs::pending_file temp(file_path);

			utils::serial save_manager;

			if (temp.file)
			{
				save_manager.m_file_handler = make_compressed_serialization_file_handler(temp.file);
				save_manager(frame_capture);

				save_manager.m_file_handler->finalize(save_manager);

				if (temp.commit(false))
				{
					rsx_log.success("Capture successful: %s", file_path);
					frame_capture.reset(*REGS(m_ctx));
					pause_emulator = true;
				}
				else
				{
					rsx_log.error("Capture failed: %s (%s)", file_path, fs::g_tls_error);
				}
			}
			else
			{
				rsx_log.fatal("Capture failed: %s (%s)", file_path, fs::g_tls_error);
			}
		}

		if (zcull_ctrl->has_pending())
		{
			// NOTE: This is a workaround for buggy games.
			// Some applications leave the zpass/stats gathering active but don't use the information.
			// This can lead to the zcull unit using up all the memory queueing up operations that never get consumed.
			// Seen in Diablo III and Yakuza 5
			zcull_ctrl->clear(this, CELL_GCM_ZPASS_PIXEL_CNT | CELL_GCM_ZCULL_STATS);
		}

		// Save current state for the next flip
		m_display.queue_frame(ctx, buffer);

		if (!forced) [[likely]]
		{
			if (!g_cfg.video.disable_FIFO_reordering)
			{
				// Try to enable FIFO optimizations
				// Only rarely useful for some games like RE4
				m_flattener.evaluate_performance(ctx->stats.draw_calls);
			}

			if (g_cfg.video.frame_skip_enabled)
			{
				ctx->frame_skip.skip_frame_ctr++;

				if (ctx->frame_skip.skip_frame_ctr >= g_cfg.video.consecutive_frames_to_draw)
					ctx->frame_skip.skip_frame_ctr = -g_cfg.video.consecutive_frames_to_skip;

				ctx->frame_skip.skip_current_frame = (ctx->frame_skip.skip_frame_ctr < 0);
			}
		}
		else
		{
			if (!g_cfg.video.disable_FIFO_reordering)
			{
				// Flattener is unusable due to forced random flips
				m_flattener.force_disable();
			}

			if (g_cfg.video.frame_skip_enabled)
			{
				rsx_log.error("Frame skip is not compatible with this application");
			}
		}

		if (pause_emulator)
		{
			Emu.Pause();
			thread_ctrl::wait_for(30'000);
		}

		// Reset current stats
		ctx->stats = {};
		m_profiler.enabled = !!g_cfg.video.debug_overlay;
	}

	void thread::request_renderer_update()
	{
		m_renderer_switch_requested = true;
		raise_backend_interrupt();
	}

	void thread::notify_tile_unbound(u32 tile)
	{
		reader_lock lock(m_renderer_lock);

		if (m_renderer)
		{
			m_renderer->notify_tile_unbound(tile);
		}
	}

	void thread::handle_emu_flip(u32 buffer)
	{
		if (m_queued_flip.in_progress)
		{
			// Rescursion not allowed!
			return;
		}

		if (!m_queued_flip.pop(buffer))
		{
			// Frame was not queued before flipping
			on_frame_end(buffer, true);
			ensure(m_queued_flip.pop(buffer));
		}

		double limit = 0.;
		const auto frame_limit = g_disable_frame_limit ? frame_limit_type::none : g_cfg.video.frame_limit;

		switch (frame_limit)
		{
		case frame_limit_type::none: limit = g_cfg.core.max_cpu_preempt_count_per_frame ? static_cast<double>(g_cfg.video.vblank_rate) : 0.; break;
		case frame_limit_type::_30: limit = 30.; break;
		case frame_limit_type::_50: limit = 50.; break;
		case frame_limit_type::_60: limit = 60.; break;
 		case frame_limit_type::_120: limit = 120.; break;
		case frame_limit_type::display_rate: limit = get_cached_display_refresh_rate(); break;
		case frame_limit_type::_auto: limit = static_cast<double>(g_cfg.video.vblank_rate); break;
		case frame_limit_type::_ps3: limit = 0.; break;
		case frame_limit_type::infinite: limit = 0.; break;
		default:
			break;
		}

		if (double limit2 = g_cfg.video.second_frame_limit; limit2 >= 0.1 && (limit2 < limit || !limit))
		{
			// Apply a second limit
			limit = limit2;
		}

		if (limit)
		{
			const u64 needed_us = static_cast<u64>(1000000 / limit);
			const u64 time = std::max<u64>(get_system_time(), target_rsx_flip_time > needed_us ? target_rsx_flip_time - needed_us : 0);

			if (int_flip_index)
			{
				if (target_rsx_flip_time > time + 1000)
				{
					const auto delay_us = target_rsx_flip_time - time;
					lv2_obj::wait_timeout(delay_us, nullptr, false);
					performance_counters.idle_time += delay_us;
				}
			}

			target_rsx_flip_time = std::max(time, target_rsx_flip_time) + needed_us;
			flip_notification_count = 1;
		}
		else if (frame_limit == frame_limit_type::_ps3)
		{
			bool exit = false;

			if (vblank_at_flip == umax)
			{
				vblank_at_flip = +vblank_count;
				flip_notification_count = 1;
				exit = true;
			}

			if (requested_vsync && (exit || vblank_at_flip == vblank_count))
			{
				// Not yet signaled, handle it later
				async_flip_requested |= flip_request::emu_requested;
				async_flip_buffer = buffer;
				return;
			}

			vblank_at_flip = umax;
		}
		else
		{
			flip_notification_count = 1;
		}

		int_flip_index += flip_notification_count;

		lv2_context->current_display_buffer = buffer;
		m_queued_flip.emu_flip = true;
		m_queued_flip.in_progress = true;
		m_queued_flip.skip_frame |= g_cfg.video.disable_video_output && !g_cfg.video.perf_overlay.enabled;

		flip(m_queued_flip);

		last_guest_flip_timestamp = get_system_time() - 1000000;
		flip_status = CELL_GCM_DISPLAY_FLIP_STATUS_DONE;
		m_queued_flip.in_progress = false;

		while (flip_notification_count--)
		{
			if (!isHLE)
			{
				sys_rsx_context_attribute(lv2_context_id, 0xFEC, buffer, 0, 0, 0);

				if (lv2_context->unsent_gcm_events)
				{
					// TODO: A proper fix
					return;
				}

				continue;
			}

			if (auto ptr = flip_handler)
			{
				intr_thread->cmd_list
				({
					{ ppu_cmd::set_args, 1 }, u64{ 1 },
					{ ppu_cmd::lle_call, ptr },
					{ ppu_cmd::sleep, 0 }
				});

				intr_thread->cmd_notify.store(1);
				intr_thread->cmd_notify.notify_one();
			}
		}
	}

	void thread::evaluate_cpu_usage_reduction_limits()
	{
		const u64 max_preempt_count = g_cfg.core.max_cpu_preempt_count_per_frame;

		if (!max_preempt_count)
		{
			frame_times.clear();
			lv2_obj::set_yield_frequency(0, 0);
			return;
		}

		const u64 current_time = get_system_time();
		const u64 current_tsc = utils::get_tsc();
		u64 preempt_count = 0;

		if (frame_times.size() >= 60)
		{
			u64 diffs = 0;

			for (usz i = 1; i < frame_times.size(); i++)
			{
				const u64 cur_diff = frame_times[i].timestamp - frame_times[i - 1].timestamp;
				diffs += cur_diff;
			}

			const usz avg_frame_time = diffs / 59;

			u32 lowered_delay = 0;
			u32 raised_delay = 0;
			bool can_reevaluate = true;
			u64 prev_preempt_count = umax;

			for (usz i = frame_times.size() - 30; i < frame_times.size(); i++)
			{
				if (prev_preempt_count == umax)
				{
					prev_preempt_count = frame_times[i].preempt_count;
					continue;
				}

				if (prev_preempt_count != frame_times[i].preempt_count)
				{
					if (prev_preempt_count > frame_times[i].preempt_count)
					{
						lowered_delay++;
					}
					else if (prev_preempt_count < frame_times[i].preempt_count)
					{
						raised_delay++;
					}

					if (i > frame_times.size() - 30)
					{
						// Slow preemption count increase
						can_reevaluate = false;
					}
				}

				prev_preempt_count = frame_times[i].preempt_count;
			}

			preempt_count = std::min<u64>(frame_times.back().preempt_count, max_preempt_count);

			u32 fails = 0;
			u32 hard_fails = 0;
			bool is_last_frame_a_fail = false;

			auto abs_dst = [](u64 a, u64 b)
			{
				return a >= b ? a - b : b - a;
			};

			for (u32 i = 1; i <= frame_times.size(); i++)
			{
				const u64 cur_diff = (i == frame_times.size() ? current_time : frame_times[i].timestamp) - frame_times[i - 1].timestamp;

				if (const u64 diff_of_diff = abs_dst(cur_diff, avg_frame_time);
					diff_of_diff >= avg_frame_time / 7)
				{
					if (diff_of_diff >= avg_frame_time / 3)
					{
						raised_delay++;
						hard_fails++;

						if (i == frame_times.size())
						{
							is_last_frame_a_fail = true;
						}
					}

					if (fails != umax)
					{
						fails++;
					}
				}
			}

			bool hard_measures_taken = false;
			const usz fps_10 = 10'000'000 / avg_frame_time;

			auto lower_preemption_count = [&]()
			{
				if (preempt_count >= 10)
				{
					preempt_count -= 10;
				}
				else
				{
					preempt_count = 0;
				}

				if ((hard_fails > 2 || fails > 20) && is_last_frame_a_fail)
				{
					hard_measures_taken = preempt_count > 1;
					preempt_count = preempt_count * 7 / 8;
					prevent_preempt_increase_tickets = 10;
				}
				else
				{
					prevent_preempt_increase_tickets = std::max<u32>(7, prevent_preempt_increase_tickets);
				}
			};

			const u64 vblank_rate_10 = g_cfg.video.vblank_rate * 10;

			if (can_reevaluate)
			{
				const bool is_avg_fps_ok = (abs_dst(fps_10, 300) < 3 || abs_dst(fps_10, 600) < 4 || abs_dst(fps_10, vblank_rate_10) < 4 || abs_dst(fps_10, vblank_rate_10 / 2) < 3);

				if (!hard_fails && fails < 6 && is_avg_fps_ok)
				{
					if (prevent_preempt_increase_tickets)
					{
						prevent_preempt_increase_tickets--;
					}
					else
					{
						preempt_count = std::min<u64>(preempt_count + 4, max_preempt_count);
					}
				}
				else
				{
					lower_preemption_count();
				}
			}
			// Sudden FPS drop detection
			else if ((fails > 13 || hard_fails > 2 || !(abs_dst(fps_10, 300) < 20 || abs_dst(fps_10, 600) < 30 || abs_dst(fps_10, g_cfg.video.vblank_rate * 10) < 30 || abs_dst(fps_10, g_cfg.video.vblank_rate * 10 / 2) < 20)) && lowered_delay < raised_delay && is_last_frame_a_fail)
			{
				lower_preemption_count();
			}

			perf_log.trace("CPU preemption control: reeval=%d, preempt_count=%llu, fails=%u, hard=%u, avg_frame_time=%llu, highered=%u, lowered=%u, taken=%u", can_reevaluate, preempt_count, fails, hard_fails, avg_frame_time, raised_delay, lowered_delay, ::g_lv2_preempts_taken.load());

			if (hard_measures_taken)
			{
				preempt_fail_old_preempt_count = std::max<u64>(preempt_fail_old_preempt_count, std::min<u64>(frame_times.back().preempt_count, max_preempt_count));
			}
			else if (preempt_fail_old_preempt_count)
			{
				perf_log.error("Lowering current preemption count significantly due to a performance drop, if this issue persists frequently consider lowering max preemptions count to 'new-count' or lower. (old-count=%llu, new-count=%llu)", preempt_fail_old_preempt_count, preempt_count);
				preempt_fail_old_preempt_count = 0;
			}

			const u64 tsc_diff = (current_tsc - frame_times.back().tsc);
			const u64 time_diff = (current_time - frame_times.back().timestamp);
			const u64 preempt_diff = tsc_diff * (1'000'000 / 30) / (time_diff * std::max<u64>(preempt_count, 1ull));

			if (!preempt_count)
			{
				lv2_obj::set_yield_frequency(0, 0);
			}
			else if (abs_dst(fps_10, 300) < 30)
			{
				// Set an upper limit so a backoff technique would be taken if there is a sudden performance drop
				// Allow 4% of no yield to reduce significantly the risk of stutter
				lv2_obj::set_yield_frequency(preempt_diff, current_tsc + (tsc_diff * (1'000'000 * 96 / (30 * 100)) / time_diff));
			}
			else if (abs_dst(fps_10, 600) < 40)
			{
				// 5% for 60fps
				lv2_obj::set_yield_frequency(preempt_diff, current_tsc + (tsc_diff * (1'000'000 * 94 / (60 * 100)) / time_diff));
			}
			else if (abs_dst(fps_10, vblank_rate_10) < 40)
			{
				lv2_obj::set_yield_frequency(preempt_diff, current_tsc + (tsc_diff * (1'000'000 * 94 / (vblank_rate_10 * 10)) / time_diff));
			}
			else if (abs_dst(fps_10, vblank_rate_10 / 2) < 30)
			{
				lv2_obj::set_yield_frequency(preempt_diff, current_tsc + (tsc_diff * (1'000'000 * 96 / ((vblank_rate_10 / 2) * 10)) / time_diff));
			}
			else
			{
				// Undetected case, last 12% is with no yield
				lv2_obj::set_yield_frequency(preempt_diff, current_tsc + (tsc_diff * 88 / 100));
			}

			frame_times.pop_front();
		}
		else
		{
			lv2_obj::set_yield_frequency(0, 0);
		}

		frame_times.push_back(frame_time_t{preempt_count, current_time, current_tsc});
	}

	void vblank_thread::set_thread(std::shared_ptr<named_thread<std::function<void()>>> thread)
	{
		std::swap(m_thread, thread);
	}

	vblank_thread& vblank_thread::operator=(thread_state state)
	{
		if (m_thread)
		{
			*m_thread = state;
		}

		return *this;
	}
} // namespace rsx
