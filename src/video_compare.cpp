#include "video_compare.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <iostream>
#include <limits>
#include <thread>
#include "conversion_geometry.h"
#include "ffmpeg.h"
#include "frame_metadata.h"
#include "playback_navigation.h"
#include "playback_seek.h"
#include "playback_timing.h"
#include "scope_manager.h"
#include "scope_window.h"
#include "sdl_event_info.h"
#include "side_aware_logger.h"
#include "sorted_flat_deque.h"
#include "string_utils.h"
#include "video_filter_context.h"
#include "video_filter_state.h"
extern "C" {
#include <libavutil/cpu.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/time.h>
}

static constexpr size_t QUEUE_SIZE = 5;

static constexpr uint32_t SLEEP_PERIOD_MS = 10;

static constexpr uint32_t ONE_SECOND_US = 1000 * 1000;
static constexpr uint32_t RESYNC_UPDATE_RATE_US = ONE_SECOND_US / 10;
static constexpr uint32_t NOMINAL_FPS_UPDATE_RATE_US = 1 * ONE_SECOND_US;

static bool env_flag_enabled(const char* name) {
  // Match SDL_setenv: on Windows SDL uses the process environment, while
  // the C runtime's getenv can retain a separate, stale environment table.
  const char* v = SDL_getenv(name);
  if (v == nullptr) {
    return false;
  }
  return (v[0] == '1') || (v[0] == 'y') || (v[0] == 'Y') || (v[0] == 't') || (v[0] == 'T');
}

static auto avpacket_deleter = [](AVPacket* packet) {
  av_packet_unref(packet);
  delete packet;
};

static auto avframe_deleter = [](AVFrame* frame) { av_frame_free(&frame); };

static inline std::pair<size_t, size_t> calculate_max_dest_dimensions(const std::map<Side, std::unique_ptr<VideoFilterer>>& video_filterers) {
  size_t max_w = 0;
  size_t max_h = 0;

  for (const auto& pair : video_filterers) {
    max_w = std::max(max_w, pair.second->dest_width());
    max_h = std::max(max_h, pair.second->dest_height());
  }

  return {max_w, max_h};
}

static inline std::pair<size_t, size_t> calculate_canvas_dimensions(const VideoCompareConfig& config, const std::map<Side, std::unique_ptr<VideoFilterer>>& video_filterers) {
  if (config.conversion_size.mode == ConversionSizeMode::Explicit) {
    return {static_cast<size_t>(config.conversion_size.width), static_cast<size_t>(config.conversion_size.height)};
  }

  return calculate_max_dest_dimensions(video_filterers);
}

static inline double calculate_shortest_duration_seconds(const std::map<Side, std::unique_ptr<Demuxer>>& demuxers) {
  double shortest = std::numeric_limits<double>::max();

  for (const auto& pair : demuxers) {
    shortest = std::min(shortest, pair.second->duration() * AV_TIME_TO_SEC);
  }

  return shortest;
}

static const int64_t NEAR_ZERO_TIME_SHIFT_THRESHOLD = playback_timing::time_ms_to_av_time(0.5);

static bool compare_av_dictionaries(AVDictionary* dict1, AVDictionary* dict2) {
  if (av_dict_count(dict1) != av_dict_count(dict2)) {
    return false;
  }

  AVDictionaryEntry* entry1 = nullptr;
  AVDictionaryEntry* entry2 = nullptr;

  while ((entry1 = av_dict_get(dict1, "", entry1, AV_DICT_IGNORE_SUFFIX))) {
    entry2 = av_dict_get(dict2, entry1->key, nullptr, 0);
    if (!entry2 || std::string(entry1->value) != std::string(entry2->value)) {
      return false;
    }
  }

  return true;
}

// The reference video runs through the same pipeline as the right videos, as one
// more right side after the last of them; it is only kept out of the Tab cycle.
static std::vector<const InputVideo*> all_right_inputs(const VideoCompareConfig& config) {
  std::vector<const InputVideo*> inputs;
  for (const auto& right_video : config.right_videos) {
    inputs.push_back(&right_video);
  }
  if (config.has_ref_video) {
    inputs.push_back(&config.ref_video);
  }
  return inputs;
}

static bool produces_same_decoded_video(const VideoCompareConfig& config) {
  if (config.right_videos.empty()) {
    return false;
  }
  const auto matches_left_decode_source = [&](const InputVideo* right_video) {
    return (config.left.file_name == right_video->file_name) && (config.left.demuxer == right_video->demuxer) && (config.left.decoder == right_video->decoder) && (config.left.hw_accel_spec == right_video->hw_accel_spec) &&
           compare_av_dictionaries(config.left.demuxer_options, right_video->demuxer_options) && compare_av_dictionaries(config.left.decoder_options, right_video->decoder_options) &&
           compare_av_dictionaries(config.left.hw_accel_options, right_video->hw_accel_options);
  };

  const auto inputs = all_right_inputs(config);
  return std::all_of(inputs.begin(), inputs.end(), matches_left_decode_source);
}

static inline AVPixelFormat determine_pixel_format(const VideoCompareConfig& config) {
  return config.use_10_bpc ? AV_PIX_FMT_RGB48LE : AV_PIX_FMT_RGB24;
}

static inline int determine_sws_flags(const bool fast) {
  return fast ? SWS_FAST_BILINEAR : (SWS_BICUBIC | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND);
}

static inline bool use_fast_input_alignment(const VideoCompareConfig& config) {
  return config.fast_input_alignment;
}

// Every video converts on its own thread, so share the cores between them
// rather than letting each ask for the whole machine.
static inline int determine_conversion_threads(const size_t number_of_videos) {
  const int cpu_count = std::max(1, av_cpu_count());

  return std::max(1, cpu_count / static_cast<int>(std::max<size_t>(1, number_of_videos)));
}

static void sleep_for_ms(const uint32_t ms) {
  std::chrono::milliseconds sleep(ms);
  std::this_thread::sleep_for(sleep);
}

// Show a centered "Press H for help" hint the first time video-compare runs.
// An empty marker in the SDL per-user preference directory records that the hint was shown.
// Persistence failures are ignored so startup can continue.
static void maybe_show_first_launch_help_hint(Display& display) {
  char* pref_path = SDL_GetPrefPath("Pixop", "video-compare");
  if (pref_path == nullptr) {
    std::cerr << "Unable to locate preferences directory; skipping first-launch help hint (" << SDL_GetError() << ")" << std::endl;
    return;
  }

  const std::string marker_path = std::string(pref_path) + "help_hint_seen";
  SDL_free(pref_path);

  std::ifstream marker(marker_path.c_str());
  if (marker) {
    return;
  }

  display.set_pending_message("Press H for help");

  std::ofstream created(marker_path.c_str());
  if (!created) {
    std::cerr << "Unable to record first-launch help hint (" << marker_path << ")" << std::endl;
  }
}

VideoCompare::~VideoCompare() = default;

VideoCompare::VideoCompare(const VideoCompareConfig& config)
    : config_(config),
      same_decoded_video_both_sides_(produces_same_decoded_video(config)),
      auto_loop_mode_(config.auto_loop_mode),
      frame_buffer_size_(config.frame_buffer_size),
      time_shift_(config.time_shift),
      time_shift_offset_av_time_(playback_timing::time_ms_to_av_time(static_cast<double>(config.time_shift.offset_ms))),
      ref_side_(config.has_ref_video ? Side::Right(config.right_videos.size()) : NONE) {
  auto install_processor = [&](auto& processor_map, const ReadyToSeek::ProcessorThread thread, const Side& side, auto processor) {
    processor_map[side] = std::move(processor);
    ready_to_seek_.init(thread, side);
  };

  // Initialize all right videos
  if (config.right_videos.empty()) {
    throw std::logic_error{"At least one right video must be supplied"};
  }

  // Initialize left video demuxer and decoder
  install_processor(demuxers_, ReadyToSeek::ProcessorThread::Demultiplexer, LEFT, std::make_unique<Demuxer>(LEFT, config.left.demuxer, config.left.file_name, config.left.demuxer_options, config.left.decoder_options));
  install_processor(
      video_decoders_, ReadyToSeek::ProcessorThread::Decoder, LEFT,
      std::make_unique<VideoDecoder>(LEFT, config.left.decoder, config.left.hw_accel_spec, demuxers_[LEFT]->video_codec_parameters(), config.left.peak_luminance_nits, config.left.hw_accel_options, config.left.decoder_options));

  const std::vector<const InputVideo*> right_inputs = all_right_inputs(config);

  // Initialize all right video demuxers and decoders (the reference video last)
  for (size_t i = 0; i < right_inputs.size(); ++i) {
    const auto& right_config = *right_inputs[i];
    Side right_side = Side::Right(i);

    // Store file name in the unified map, which only holds the Tab-selectable videos
    if (right_side != ref_side_) {
      right_video_info_[right_side].file_name = right_config.file_name;
    }

    install_processor(demuxers_, ReadyToSeek::ProcessorThread::Demultiplexer, right_side, std::make_unique<Demuxer>(right_side, right_config.demuxer, right_config.file_name, right_config.demuxer_options, right_config.decoder_options));
    install_processor(video_decoders_, ReadyToSeek::ProcessorThread::Decoder, right_side,
                      std::make_unique<VideoDecoder>(right_side, right_config.decoder, right_config.hw_accel_spec, demuxers_[right_side]->video_codec_parameters(), right_config.peak_luminance_nits, right_config.hw_accel_options,
                                                     right_config.decoder_options));
  }

  // Create VideoFilterContext to manage all videos for consistent auto-filter determination
  VideoFilterContext video_filter_context;
  video_filter_context.add(LEFT, demuxers_[LEFT].get(), video_decoders_[LEFT].get(), config.left.color_trc);

  for (size_t i = 0; i < right_inputs.size(); ++i) {
    const auto& right_config = *right_inputs[i];
    Side right_side = Side::Right(i);
    video_filter_context.add(right_side, demuxers_[right_side].get(), video_decoders_[right_side].get(), right_config.color_trc);
  }

  // Initialize filterers using VideoFilterContext for consistent auto-filter determination
  install_processor(video_filterers_, ReadyToSeek::ProcessorThread::Filterer, LEFT,
                    std::make_unique<VideoFilterer>(LEFT, demuxers_[LEFT].get(), video_decoders_[LEFT].get(), config.left.tone_mapping_mode, config.left.boost_tone, config.left.video_filters, config.left.color_space,
                                                    config.left.color_range, config.left.color_primaries, config.left.color_trc, &video_filter_context, config.disable_auto_filters));

  // For each right video, use VideoFilterContext for auto-filter determination
  for (size_t i = 0; i < right_inputs.size(); ++i) {
    const auto& right_config = *right_inputs[i];
    Side right_side = Side::Right(i);

    install_processor(video_filterers_, ReadyToSeek::ProcessorThread::Filterer, right_side,
                      std::make_unique<VideoFilterer>(right_side, demuxers_[right_side].get(), video_decoders_[right_side].get(), right_config.tone_mapping_mode, right_config.boost_tone, right_config.video_filters, right_config.color_space,
                                                      right_config.color_range, right_config.color_primaries, right_config.color_trc, &video_filter_context, config.disable_auto_filters));
  }

  // Calculate canvas dimensions from conversion-size policy
  {
    const auto dims = calculate_canvas_dimensions(config_, video_filterers_);
    canvas_width_ = dims.first;
    canvas_height_ = dims.second;
  }

  // Initialize format converters
  const bool initial_fast_input_alignment = use_fast_input_alignment(config_);
  recreate_format_converters(determine_sws_flags(initial_fast_input_alignment));

  // Calculate shortest duration
  shortest_duration_ = calculate_shortest_duration_seconds(demuxers_);

  timer_ = std::make_unique<Timer>();

  // Initialize queues for all videos
  for (const auto& pair : demuxers_) {
    const Side& side = pair.first;
    packet_queues_[side] = std::make_unique<PacketQueue>(QUEUE_SIZE);
    decoded_frame_queues_[side] = std::make_shared<DecodedFrameQueue>(QUEUE_SIZE);
    filtered_frame_queues_[side] = std::make_unique<FrameQueue>(QUEUE_SIZE);
    converted_frame_queues_[side] = std::make_unique<FrameQueue>(QUEUE_SIZE);

    // Initialize media frame detection state
    auto& detection_state = media_frame_detection_states_[side];
    detection_state.cardinality.store(MediaFrameCardinality::Unknown, std::memory_order_relaxed);
    detection_state.decoded_count.store(0, std::memory_order_relaxed);
    detection_state.last_counted_pts.store(std::numeric_limits<int64_t>::min(), std::memory_order_relaxed);
  }
  auto dump_video_info = [&](const Side& side, const std::string& file_name) {
    const std::string dimensions = string_sprintf("%dx%d", video_decoders_[side]->width(), video_decoders_[side]->height());
    const std::string pixel_format_and_color_space =
        stringify_pixel_format(video_decoders_[side]->pixel_format(), video_decoders_[side]->color_range(), video_decoders_[side]->color_space(), video_decoders_[side]->color_primaries(), video_decoders_[side]->color_trc());

    std::string aspect_ratio;

    if (video_decoders_[side]->is_anamorphic(demuxers_[side].get())) {
      const AVRational display_aspect_ratio = video_decoders_[side]->display_aspect_ratio(demuxers_[side].get());
      aspect_ratio = string_sprintf(" [DAR %d:%d]", display_aspect_ratio.num, display_aspect_ratio.den);
    }

    // clang-format off
    auto info = string_sprintf(
      "Input: %9s%s, %s, %s, %s, %s, %s, %s, %s, %s, %s",
      dimensions.c_str(),
      aspect_ratio.c_str(),
      format_duration(demuxers_[side]->duration() * AV_TIME_TO_SEC).c_str(),
      stringify_frame_rate(demuxers_[side]->guess_frame_rate(), video_decoders_[side]->codec_context()->field_order).c_str(),
      stringify_decoder(video_decoders_[side].get()).c_str(),
      pixel_format_and_color_space.c_str(),
      demuxers_[side]->format_name().c_str(),
      file_name.c_str(),
      stringify_file_size(demuxers_[side]->file_size(), 2).c_str(),
      stringify_bit_rate(demuxers_[side]->bit_rate(), 1).c_str(),
      video_filterers_[side]->resolved_filter_description().c_str()
    );
    // clang-format on

    sa_log_info(side, info);
  };

  dump_video_info(LEFT, config.left.file_name.c_str());
  for (size_t i = 0; i < config.right_videos.size(); ++i) {
    Side right_side = Side::Right(i);
    dump_video_info(right_side, config.right_videos[i].file_name.c_str());
  }
  if (ref_side_.is_valid()) {
    std::cout << "Reference video (" << ref_side_.to_string() << ", hold Q to show it over both sides):" << std::endl;
    dump_video_info(ref_side_, config.ref_video.file_name.c_str());
  }

  // Initialize metadata overlay
  auto collect_metadata = [&](const Side& side) -> VideoMetadata {
    VideoMetadata metadata;

    const std::string dimensions = string_sprintf("%dx%d", video_decoders_[side]->width(), video_decoders_[side]->height());
    metadata.set(MetadataProperties::RESOLUTION, dimensions);

    const AVRational sample_aspect_ratio = video_decoders_[side]->sample_aspect_ratio(demuxers_[side].get(), true);
    const AVRational display_aspect_ratio = video_decoders_[side]->display_aspect_ratio(demuxers_[side].get());

    if (sample_aspect_ratio.num > 0) {
      metadata.set(MetadataProperties::SAMPLE_ASPECT_RATIO, string_sprintf("%d:%d", sample_aspect_ratio.num, sample_aspect_ratio.den));
      metadata.set(MetadataProperties::DISPLAY_ASPECT_RATIO, string_sprintf("%d:%d", display_aspect_ratio.num, display_aspect_ratio.den));
    } else {
      metadata.set(MetadataProperties::SAMPLE_ASPECT_RATIO, "unknown");
      metadata.set(MetadataProperties::DISPLAY_ASPECT_RATIO, "unknown");
    }

    metadata.set(MetadataProperties::CODEC, video_decoders_[side]->codec()->name);
    metadata.set(MetadataProperties::FRAME_RATE, stringify_frame_rate_only(demuxers_[side]->guess_frame_rate()));
    metadata.set(MetadataProperties::FIELD_ORDER, stringify_field_order(video_decoders_[side]->codec_context()->field_order, "unknown"));
    metadata.set(MetadataProperties::DURATION, format_duration(demuxers_[side]->duration() * AV_TIME_TO_SEC));
    metadata.set(MetadataProperties::BIT_RATE, stringify_bit_rate(demuxers_[side]->bit_rate(), 1));
    metadata.set(MetadataProperties::FILE_SIZE, stringify_file_size(demuxers_[side]->file_size(), 2));
    metadata.set(MetadataProperties::CONTAINER, demuxers_[side]->format_name());
    metadata.set(MetadataProperties::PIXEL_FORMAT, av_get_pix_fmt_name(video_decoders_[side]->pixel_format()));
    metadata.set(MetadataProperties::COLOR_SPACE, av_color_space_name(video_decoders_[side]->color_space()));
    metadata.set(MetadataProperties::COLOR_PRIMARIES, av_color_primaries_name(video_decoders_[side]->color_primaries()));
    metadata.set(MetadataProperties::TRANSFER_CURVE, av_color_transfer_name(video_decoders_[side]->color_trc()));
    metadata.set(MetadataProperties::COLOR_RANGE, av_color_range_name(video_decoders_[side]->color_range()));
    metadata.set(MetadataProperties::HARDWARE_ACCELERATION, video_decoders_[side]->is_hw_accelerated() ? video_decoders_[side]->hw_accel_name() : "None");
    metadata.set(MetadataProperties::FILTERS, video_filterers_[side]->resolved_filter_description());

    return metadata;
  };

  for (size_t i = 0; i < config.right_videos.size(); ++i) {
    Side right_side = Side::Right(i);
    right_video_info_[right_side].metadata = collect_metadata(right_side);
  }

  left_video_metadata_ = collect_metadata(LEFT);

  update_decoder_mode(std::llabs(time_shift_offset_av_time_));

  const Side active_right = Side::Right(active_right_index_);
  const auto right_it = right_video_info_.find(active_right);
  const std::string right_file_name = (right_it != right_video_info_.end()) ? right_it->second.file_name : right_video_info_.begin()->second.file_name;

  display_ = std::make_unique<Display>(config_.display_number, config_.display_mode, config_.verbose, config_.fit_window_to_usable_bounds, config_.high_dpi_allowed, config_.ui_scale, config_.font_selection, config_.aspect_lock_mode,
                                       config_.aspect_view_mode, config_.use_10_bpc, use_fast_input_alignment(config_), config_.bilinear_texture_filtering, config_.conversion_fit, config_.window_size, canvas_width_, canvas_height_,
                                       shortest_duration_, config_.wheel_sensitivity, config_.start_in_subtraction_mode, config_.start_in_fullscreen, config_.left.file_name, right_file_name);
  display_->set_num_right_videos(right_video_info_.size());
  display_->set_active_right_index(active_right_index_);
  {
    std::vector<std::string> all_right_names;
    for (size_t i = 0; i < right_video_info_.size(); i++) {
      all_right_names.push_back(right_video_info_[Side::Right(i)].file_name);
    }
    display_->set_all_right_file_names(all_right_names);
  }
  display_->update_metadata(left_video_metadata_, right_video_info_[active_right].metadata);
  if (ref_side_.is_valid()) {
    display_->set_ref_file_name(config.ref_video.file_name);
  }

  scope_manager_ = std::make_unique<ScopeManager>(config.scopes, config.use_10_bpc, config.display_number);

  // Move focus to main window if any scope windows are enabled
  if (config.scopes.histogram || config.scopes.vectorscope || config.scopes.waveform) {
    display_->focus_main_window();
  }

  // Display is constructed (SDL is initialized and the centered-message path is ready).
  maybe_show_first_launch_help_hint(*display_);
}

void VideoCompare::recreate_format_converter_for_side(const Side& side, const int sws_flags) {
  const AVPixelFormat output_pixel_format = determine_pixel_format(config_);

  const auto& filterer = video_filterers_.at(side);
  ready_to_seek_.init(ReadyToSeek::ProcessorThread::Converter, side);
  format_converters_[side] = std::make_unique<FormatConverter>(filterer->dest_width(), filterer->dest_height(), canvas_width_, canvas_height_, filterer->dest_pixel_format(), output_pixel_format, video_decoders_[side]->color_space(),
                                                               video_decoders_[side]->color_range(), config_.conversion_fit, side, sws_flags, determine_conversion_threads(video_filterers_.size()));
}

void VideoCompare::recreate_format_converters(const int sws_flags) {
  format_converters_.clear();

  for (const auto& pair : video_filterers_) {
    recreate_format_converter_for_side(pair.first, sws_flags);
  }
}

void VideoCompare::operator()() {
  // Launch all threads
  for (const auto& pair : demuxers_) {
    const Side& side = pair.first;

    stages_.emplace_back([this, side]() { demultiplex(side); });
    stages_.emplace_back([this, side]() { decode_video(side); });
    stages_.emplace_back([this, side]() { filter_video(side); });
    stages_.emplace_back([this, side]() { format_convert_video(side); });
  }

  compare();

  for (auto& stage : stages_) {
    stage.join();
  }

  exception_holder_.rethrow_stored_exception();
}

void VideoCompare::demultiplex(const Side& side) {
  ScopedLogSide scoped_log_side(side);

  try {
    while (keep_running()) {
      // Wait for decoder to drain
      if (seeking_ && ready_to_seek_.get(ReadyToSeek::ProcessorThread::Decoder, side)) {
        ready_to_seek_.set(ReadyToSeek::ProcessorThread::Demultiplexer, side);

        sleep_for_ms(SLEEP_PERIOD_MS);
        continue;
      }
      // Sleep if we are finished for now
      if (packet_queues_[side]->is_stopped() || (side.is_right() && single_decoder_mode_)) {
        sleep_for_ms(SLEEP_PERIOD_MS);
        continue;
      }

      // Create AVPacket
      AVPacketUniquePtr packet{new AVPacket, avpacket_deleter};
      av_init_packet(packet.get());
      packet->data = nullptr;

      // Read frame into AVPacket
      if (!(*demuxers_[side])(*packet)) {
        // Enter wait state if EOF
        packet_queues_[side]->stop();
        continue;
      }

      // Move into queue if first video stream
      if (packet->stream_index == demuxers_[side]->video_stream_index()) {
        packet_queues_[side]->push(std::move(packet));
      }
    }
  } catch (...) {
    exception_holder_.store_current_exception();
    quit_all_queues();
  }
}

void VideoCompare::decode_video(const Side& side) {
  ScopedLogSide scoped_log_side(side);

  try {
    while (keep_running()) {
      // Sleep if we are finished for now
      if (decoded_frame_queues_[side]->is_stopped() || (side.is_right() && single_decoder_mode_)) {
        if (seeking_) {
          // Flush the decoder
          video_decoders_[side]->flush();

          // Seeks are now OK
          ready_to_seek_.set(ReadyToSeek::ProcessorThread::Decoder, side);
        }

        sleep_for_ms(SLEEP_PERIOD_MS);
        continue;
      }

      AVPacketUniquePtr packet{nullptr, avpacket_deleter};

      // Read packet from queue
      if (!packet_queues_[side]->pop(packet)) {
        // Flush remaining frames cached in the decoder
        while (process_packet(side, packet.get())) {
          ;
        }

        // Enter wait state
        decoded_frame_queues_[side]->stop();
        if (single_decoder_mode_) {
          for (auto& pair : decoded_frame_queues_) {
            if (pair.first.is_right()) {
              pair.second->stop();
            }
          }
        }
        continue;
      }

      // If the packet didn't send, receive more frames and try again
      while (!seeking_ && !process_packet(side, packet.get())) {
        ;
      }
    }
  } catch (...) {
    exception_holder_.store_current_exception();
    quit_all_queues();
  }
}

bool VideoCompare::process_packet(const Side& side, AVPacket* packet) {
  bool sent = video_decoders_[side]->send(packet);

  while (true) {
    AVFrameSharedPtr frame_decoded{av_frame_alloc(), avframe_deleter};

    // If a whole frame has been decoded, adjust time stamps and add to queue
    if (!video_decoders_[side]->receive(frame_decoded.get(), demuxers_[side].get())) {
      break;
    }

    AVFrameSharedPtr frame_for_filtering;

    if (frame_decoded->format == video_decoders_[side]->hw_pixel_format()) {
      AVFrameSharedPtr sw_frame_decoded{av_frame_alloc(), avframe_deleter};

      // Transfer data from GPU to CPU
      if (av_hwframe_transfer_data(sw_frame_decoded.get(), frame_decoded.get(), 0) < 0) {
        throw std::runtime_error("Error transferring frame from GPU to CPU");
      }
      if (av_frame_copy_props(sw_frame_decoded.get(), frame_decoded.get()) < 0) {
        throw std::runtime_error("Copying SW frame properties");
      }

      frame_for_filtering = sw_frame_decoded;
    } else {
      frame_for_filtering = frame_decoded;
    }

    if (!decoded_frame_queues_[side]->push(frame_for_filtering)) {
      return sent;
    }
    note_decoded_frame(side, frame_for_filtering->pts);

    // Send the decoded frame to all right filterers when a single decoder drives all sides.
    if (single_decoder_mode_ && side.is_left()) {
      for (auto& pair : decoded_frame_queues_) {
        if (pair.first.is_right()) {
          pair.second->push(frame_for_filtering);
          note_decoded_frame(pair.first, frame_for_filtering->pts);
        }
      }
    }
  }

  return sent;
}

void VideoCompare::filter_decoded_frame(const Side& side, AVFrameSharedPtr frame_decoded) {
  // send decoded frame to filterer
  if (!video_filterers_[side]->send(frame_decoded.get())) {
    throw std::runtime_error("Error while feeding the filter graph");
  }

  while (true) {
    AVFrameUniquePtr frame_filtered{av_frame_alloc(), avframe_deleter};

    // get next filtered frame
    if (!video_filterers_[side]->receive(frame_filtered.get())) {
      break;
    }

    if (!filtered_frame_queues_[side]->push(std::move(frame_filtered))) {
      return;
    }
  }

  return;
}

void VideoCompare::filter_video(const Side& side) {
  ScopedLogSide scoped_log_side(side);

  try {
    while (keep_running()) {
      if (filtered_frame_queues_[side]->is_stopped()) {
        if (seeking_) {
          ready_to_seek_.set(ReadyToSeek::ProcessorThread::Filterer, side);
        }

        sleep_for_ms(SLEEP_PERIOD_MS);
        continue;
      }

      AVFrameSharedPtr frame_to_filter;

      if (decoded_frame_queues_[side]->pop(frame_to_filter)) {
        filter_decoded_frame(side, frame_to_filter);
      } else if (decoded_frame_queues_[side]->is_stopped() || seeking_) {
        // Close the filter source
        video_filterers_[side]->close_src();

        // Flush the filter graph
        filter_decoded_frame(side, nullptr);

        // Stop filtering
        filtered_frame_queues_[side]->stop();
      }
    }
  } catch (...) {
    exception_holder_.store_current_exception();
    quit_all_queues();
  }
}

void VideoCompare::format_convert_video(const Side& side) {
  ScopedLogSide scoped_log_side(side);

  try {
    while (keep_running()) {
      if (converted_frame_queues_[side]->is_stopped()) {
        if (seeking_) {
          ready_to_seek_.set(ReadyToSeek::ProcessorThread::Converter, side);
        }

        sleep_for_ms(SLEEP_PERIOD_MS);
        continue;
      }

      AVFrameUniquePtr frame_filtered{av_frame_alloc(), avframe_deleter};

      if (filtered_frame_queues_[side]->pop(frame_filtered)) {
        // scale and convert pixel format before pushing to frame queue for displaying
        AVFrameUniquePtr frame_converted{av_frame_alloc(), avframe_deleter};

        if (av_frame_copy_props(frame_converted.get(), frame_filtered.get()) < 0) {
          throw std::runtime_error("Copying filtered frame properties");
        }

        // must be a refcounted buffer, otherwise the converter swaps in one of
        // its own and this frame's data is orphaned
        frame_converted->format = format_converters_[side]->dest_pixel_format();
        frame_converted->width = format_converters_[side]->dest_width();
        frame_converted->height = format_converters_[side]->dest_height();

        if (av_frame_get_buffer(frame_converted.get(), 64) < 0) {
          throw std::runtime_error("Allocating converted picture");
        }
        (*format_converters_[side])(frame_filtered.get(), frame_converted.get());

        converted_frame_queues_[side]->push(std::move(frame_converted));
      } else if (filtered_frame_queues_[side]->is_stopped() || seeking_) {
        // Stop filtering
        converted_frame_queues_[side]->stop();
      }
    }
  } catch (...) {
    exception_holder_.store_current_exception();
    quit_all_queues();
  }
}

bool VideoCompare::keep_running() const {
  return !display_->get_quit() && !exception_holder_.has_exception();
}

void VideoCompare::quit_all_queues() {
  for (const auto& pair : demuxers_) {
    const Side& side = pair.first;

    converted_frame_queues_[side]->quit();
    filtered_frame_queues_[side]->quit();
    decoded_frame_queues_[side]->quit();
    packet_queues_[side]->quit();
  }
}

// Single decoder mode parks the demux and decode threads of EVERY right side and
// feeds them all from the left decoder's fan-out, so it may only be entered while
// no right video is shifted away from the left: pass the largest shift any of them
// carries, as an absolute AV-time value.
void VideoCompare::update_decoder_mode(const int64_t max_abs_right_time_shift) {
  single_decoder_mode_ = same_decoded_video_both_sides_ && (av_q2d(time_shift_.multiplier) == 1.0) && (max_abs_right_time_shift < NEAR_ZERO_TIME_SHIFT_THRESHOLD);
}

void VideoCompare::note_decoded_frame(const Side& side, const int64_t pts) {
  auto& detection_state = media_frame_detection_states_.at(side);
  auto& last_pts = detection_state.last_counted_pts;
  const int64_t previous_pts = last_pts.exchange(pts, std::memory_order_relaxed);

  if (previous_pts == pts) {
    return;
  }

  const int decoded_count = detection_state.decoded_count.fetch_add(1, std::memory_order_relaxed) + 1;

  if (decoded_count == 1) {
    detection_state.cardinality.store(MediaFrameCardinality::SingleFrame, std::memory_order_relaxed);
  } else if (decoded_count >= 2) {
    detection_state.cardinality.store(MediaFrameCardinality::MultiFrame, std::memory_order_relaxed);
  }
}

void VideoCompare::refresh_side_filter_metadata(const Side& side, const std::string& filters) {
  if (side.is_left()) {
    left_video_metadata_.set(MetadataProperties::FILTERS, filters);
  } else {
    right_video_info_[side].metadata.set(MetadataProperties::FILTERS, filters);
  }
}

bool VideoCompare::handle_pending_crop_request(const Side& active_right) {
  const PendingCropRequest crop_request = display_->get_and_clear_pending_crop_request();
  if (!crop_request.clear_requested && !crop_request.valid) {
    return false;
  }

  const video_filter_state::InteractiveCropTargets crop_targets = video_filter_state::resolve_interactive_crop_targets(crop_request.apply_left, crop_request.apply_right, crop_request.swap_left_right, crop_request.right_target_index);
  const video_filter_state::SelectedRight selected_right = video_filter_state::selected_right(crop_targets.right_index, right_video_info_.size());
  const Side resolved_left_side = LEFT;
  const Side resolved_right_side = selected_right.valid ? Side::Right(selected_right.index) : active_right;

  static constexpr int kMinCropDimension = 2;

  struct PreparedSideCrop {
    bool valid{false};
    bool no_content_intersection{false};
    SDL_Rect mapped{};
    SDL_Rect composed{};
  };

  auto prepare_crop_for_side = [&](const Side& side) -> PreparedSideCrop {
    PreparedSideCrop result;

    const int side_w = std::max(1, static_cast<int>(video_filterers_[side]->dest_width()));
    const int side_h = std::max(1, static_cast<int>(video_filterers_[side]->dest_height()));
    const std::pair<int, int> crop_space = video_filterers_[side]->crop_space_dimensions();
    if (canvas_width_ == 0 || canvas_height_ == 0) {
      return result;
    }
    if (side_w < kMinCropDimension || side_h < kMinCropDimension || crop_space.first < kMinCropDimension || crop_space.second < kMinCropDimension) {
      return result;
    }
    const auto clamp_to = [](const int value, const int min_value, const int max_value) { return std::max(min_value, std::min(value, max_value)); };

    SDL_Rect mapped;
    if (config_.conversion_fit == ConversionFit::Native) {
      const MappedContentRect mapped_content =
          canvas_selection_to_content_crop(ConversionFit::Native, static_cast<int>(canvas_width_), static_cast<int>(canvas_height_), side_w, side_h, {crop_request.rect.x, crop_request.rect.y, crop_request.rect.w, crop_request.rect.h});
      if (!mapped_content.valid) {
        result.no_content_intersection = true;
        return result;
      }
      mapped = {
          clamp_to(mapped_content.x, 0, side_w - 1),
          clamp_to(mapped_content.y, 0, side_h - 1),
          std::max(kMinCropDimension, mapped_content.width),
          std::max(kMinCropDimension, mapped_content.height),
      };
    } else {
      // Stretch mapping is the pre-helper formula so a positive 1px canvas selection
      // that rounds to 0 is still lifted to kMinCropDimension (see tests/test_conversion_geometry.cpp).
      mapped = {
          clamp_to(static_cast<int>(std::llround(static_cast<double>(crop_request.rect.x) * side_w / canvas_width_)), 0, side_w - 1),
          clamp_to(static_cast<int>(std::llround(static_cast<double>(crop_request.rect.y) * side_h / canvas_height_)), 0, side_h - 1),
          std::max(kMinCropDimension, static_cast<int>(std::llround(static_cast<double>(crop_request.rect.w) * side_w / canvas_width_))),
          std::max(kMinCropDimension, static_cast<int>(std::llround(static_cast<double>(crop_request.rect.h) * side_h / canvas_height_))),
      };
    }
    mapped.w = std::min(mapped.w, side_w - mapped.x);
    mapped.h = std::min(mapped.h, side_h - mapped.y);
    if (mapped.w < kMinCropDimension || mapped.h < kMinCropDimension) {
      return result;
    }

    const CropState previous = video_filter_state::current_crop_from_history(crop_history_[side]);
    const CropState composed_state = video_filter_state::map_display_rect_to_crop_space({mapped.x, mapped.y, mapped.w, mapped.h}, side_w, side_h, previous, crop_space.first, crop_space.second);
    if (composed_state.rect.w < kMinCropDimension || composed_state.rect.h < kMinCropDimension) {
      return result;
    }

    result.valid = true;
    result.mapped = mapped;
    result.composed = {composed_state.rect.x, composed_state.rect.y, composed_state.rect.w, composed_state.rect.h};
    return result;
  };

  std::vector<Side> affected;
  auto commit_crop_for_side = [&](const Side& side, const PreparedSideCrop& prepared) {
    const CropState next{{prepared.composed.x, prepared.composed.y, prepared.composed.w, prepared.composed.h}, true};
    if (!push_crop_state_to_side(side, next)) {
      return false;
    }
    affected.push_back(side);
    return true;
  };

  bool crop_changed = false;
  if (crop_request.clear_requested) {
    return undo_last_crop_operation();
  } else if (crop_request.valid) {
    const bool apply_both = crop_targets.apply_to_left && crop_targets.apply_to_right;
    const bool left_supported = !crop_targets.apply_to_left || (video_filterers_.find(resolved_left_side) != video_filterers_.end() && video_filterers_.at(resolved_left_side)->interactive_crop_supported());
    const bool right_supported = !crop_targets.apply_to_right || (video_filterers_.find(resolved_right_side) != video_filterers_.end() && video_filterers_.at(resolved_right_side)->interactive_crop_supported());
    if (!left_supported || !right_supported) {
      if (crop_request.apply_left && crop_request.apply_right) {
        display_->notify_user("Cannot apply crop: post-filters change spatial coordinates");
      } else if (crop_request.apply_left) {
        display_->notify_user("Cannot crop left: post-filters change spatial coordinates");
      } else {
        display_->notify_user("Cannot crop right: post-filters change spatial coordinates");
      }
      return false;
    }

    const PreparedSideCrop left_prep = crop_targets.apply_to_left ? prepare_crop_for_side(resolved_left_side) : PreparedSideCrop{};
    const PreparedSideCrop right_prep = crop_targets.apply_to_right ? prepare_crop_for_side(resolved_right_side) : PreparedSideCrop{};

    if (apply_both) {
      if (!left_prep.valid || !right_prep.valid) {
        if (left_prep.no_content_intersection || right_prep.no_content_intersection) {
          display_->notify_user("Crop selection does not intersect content on both sides");
        }
      } else {
        crop_changed = commit_crop_for_side(resolved_left_side, left_prep) || crop_changed;
        crop_changed = commit_crop_for_side(resolved_right_side, right_prep) || crop_changed;
      }
    } else {
      if (crop_targets.apply_to_left) {
        if (!left_prep.valid) {
          if (left_prep.no_content_intersection && config_.conversion_fit == ConversionFit::Native) {
            display_->notify_user(string_sprintf("Crop selection does not intersect %s content", resolved_left_side.to_string().c_str()));
          }
        } else {
          crop_changed = commit_crop_for_side(resolved_left_side, left_prep) || crop_changed;
        }
      }
      if (crop_targets.apply_to_right) {
        if (!right_prep.valid) {
          if (right_prep.no_content_intersection && config_.conversion_fit == ConversionFit::Native) {
            display_->notify_user(string_sprintf("Crop selection does not intersect %s content", resolved_right_side.to_string().c_str()));
          }
        } else {
          crop_changed = commit_crop_for_side(resolved_right_side, right_prep) || crop_changed;
        }
      }
    }
  }

  if (!crop_changed) {
    return false;
  }

  record_crop_operation(affected);
  scope_update_state_.reset();
  return true;
}

bool VideoCompare::push_crop_state_to_side(const Side& dest, const CropState& source) {
  CropState next;
  if (!video_filter_state::record_crop_if_changed(crop_history_[dest], video_filterers_.at(dest)->crop_state(), source, next)) {
    return false;
  }
  return video_filterers_.at(dest)->set_crop_state(next);
}

bool VideoCompare::pop_crop_state_from_side(const Side& dest) {
  auto& history = crop_history_[dest];
  if (history.empty()) {
    return false;
  }
  history.pop_back();
  return video_filterers_.at(dest)->set_crop_state(video_filter_state::current_crop_from_history(history));
}

void VideoCompare::record_crop_operation(std::vector<Side> sides) {
  if (!sides.empty()) {
    crop_operations_.push_back(std::move(sides));
  }
}

bool VideoCompare::undo_last_crop_operation() {
  if (crop_operations_.empty()) {
    return false;
  }
  const std::vector<Side> sides = crop_operations_.back();
  crop_operations_.pop_back();
  bool changed = false;
  for (const Side& side : sides) {
    changed = pop_crop_state_from_side(side) || changed;
  }
  if (changed) {
    scope_update_state_.reset();
  }
  return changed;
}

bool VideoCompare::handle_pending_crop_copy() {
  const PendingCropCopy pending = display_->get_and_clear_pending_crop_copy();
  if (pending.request == CropCopyRequest::None) {
    return false;
  }

  const video_filter_state::CropCopyPlan plan = video_filter_state::resolve_crop_copy(pending.request, pending.swap_left_right, pending.right_target_index, right_video_info_.size());
  if (!plan.valid) {
    return false;
  }

  const Side source_side = plan.source_is_left ? LEFT : Side::Right(plan.source_right_index);
  if (video_filterers_.find(source_side) == video_filterers_.end()) {
    return false;
  }
  const CropState source = video_filterers_.at(source_side)->crop_state();
  const std::pair<int, int> source_space = video_filterers_.at(source_side)->crop_space_dimensions();

  std::vector<Side> destinations;
  if (plan.dest_is_left) {
    destinations.push_back(LEFT);
  }
  if (plan.copy_to_all_rights) {
    for (const auto& pair : video_filterers_) {
      if (pair.first.is_right()) {
        destinations.push_back(pair.first);
      }
    }
  } else if (!plan.dest_is_left) {
    destinations.push_back(Side::Right(plan.dest_right_index));
  }

  std::vector<Side> affected;
  for (const Side& dest : destinations) {
    if (video_filterers_.find(dest) == video_filterers_.end()) {
      continue;
    }
    const std::pair<int, int> dest_space = video_filterers_.at(dest)->crop_space_dimensions();
    const CropState mapped = video_filter_state::map_crop_state(source, source_space.first, source_space.second, dest_space.first, dest_space.second);
    if (push_crop_state_to_side(dest, mapped)) {
      affected.push_back(dest);
    }
  }

  if (affected.empty()) {
    return false;
  }

  if (pending.request == CropCopyRequest::LeftToAllRights) {
    display_->notify_user("Copied left crop to all right videos");
  } else {
    display_->notify_user("Copied right crop to left");
  }

  record_crop_operation(affected);
  scope_update_state_.reset();
  return true;
}

bool VideoCompare::handle_pending_crop_clear() {
  const PendingCropClear pending = display_->get_and_clear_pending_crop_clear();
  if (pending.request == CropClearRequest::None) {
    return false;
  }

  const video_filter_state::CropClearPlan plan = video_filter_state::resolve_crop_clear(pending.request, pending.swap_left_right, pending.right_target_index, right_video_info_.size());
  if (!plan.valid) {
    return false;
  }

  const Side dest = plan.dest_is_left ? LEFT : Side::Right(plan.dest_right_index);
  if (video_filterers_.find(dest) == video_filterers_.end()) {
    return false;
  }
  if (!push_crop_state_to_side(dest, CropState{})) {
    return false;
  }

  if (pending.request == CropClearRequest::VisualLeft) {
    display_->notify_user("Cleared left crop");
  } else {
    display_->notify_user("Cleared right crop");
  }

  record_crop_operation({dest});
  scope_update_state_.reset();
  return true;
}

std::vector<Side> VideoCompare::consume_filter_changes() {
  std::vector<Side> changed_sides;
  for (const auto& pair : video_filterers_) {
    if (pair.second->consume_filter_change()) {
      changed_sides.push_back(pair.first);
    }
  }
  return changed_sides;
}

void VideoCompare::dump_debug_info(const int frame_number, const int64_t effective_right_time_shift, const int average_refresh_time) {
  std::cout << "FRAME: " << frame_number << std::endl;
  std::cout << "keep_running()=" << keep_running() << std::endl;
  std::cout << "has_exception()=" << exception_holder_.has_exception() << std::endl;
  std::cout << "seeking=" << seeking_ << std::endl;
  std::cout << "effective_right_time_shift=" << effective_right_time_shift << std::endl;
  std::cout << "single_decoder_mode=" << single_decoder_mode_ << std::endl;
  std::cout << "average_refresh_time=" << average_refresh_time << std::endl;
  std::cout << "active_right_index=" << active_right_index_ << std::endl;

  for (const auto& pair : packet_queues_) {
    std::cout << pair.first.to_string() << " packet demuxer: size=" << pair.second->size() << ", is_stopped=" << pair.second->is_stopped() << ", quit=" << pair.second->is_quit() << std::endl;
  }
  for (const auto& pair : decoded_frame_queues_) {
    std::cout << pair.first.to_string() << " decoder: size=" << pair.second->size() << ", is_stopped=" << pair.second->is_stopped() << ", quit=" << pair.second->is_quit() << std::endl;
  }
  for (const auto& pair : filtered_frame_queues_) {
    std::cout << pair.first.to_string() << " filterer: size=" << pair.second->size() << ", is_stopped=" << pair.second->is_stopped() << ", quit=" << pair.second->is_quit() << std::endl;
  }
  for (const auto& pair : converted_frame_queues_) {
    std::cout << pair.first.to_string() << " format converter: size=" << pair.second->size() << ", is_stopped=" << pair.second->is_stopped() << ", quit=" << pair.second->is_quit() << std::endl;
  }
  for (const auto& pair : media_frame_detection_states_) {
    const MediaFrameCardinality cardinality = pair.second.cardinality.load(std::memory_order_relaxed);
    std::cout << pair.first.to_string() << " media frame cardinality: " << (cardinality == MediaFrameCardinality::Unknown ? "Unknown" : (cardinality == MediaFrameCardinality::SingleFrame ? "SingleFrame" : "MultiFrame")) << std::endl;
  }

  std::cout << "all_are_idle()=" << ready_to_seek_.all_are_idle() << std::endl;

  std::cout << "--------------------------------------------------" << std::endl;
}

struct SideState {
  SideState(const Side& side, const Demuxer* demuxer) : side_(side), start_time_(demuxer->video_start_time() * AV_TIME_TO_SEC), frame_rate_(demuxer->guess_frame_rate()), frame_duration_deque_(8) {
    if (start_time_ > 0) {
      sa_log_info(side, string_sprintf("Video has a start time of %s - timestamps will be shifted so they start at zero!", format_position(start_time_, true).c_str()));
    }
  }

  const Side side_;

  const float start_time_;

  // The container's own frame rate, kept as the rational it is: reporting which
  // frame this is divides by it, and 59.94 fps rounded to whole microseconds
  // loses a frame every 25000 or so.
  const AVRational frame_rate_;

  std::deque<AVFrameUniquePtr> frames_;
  // Playback synchronization can discard frames and replace the buffer head.
  // Such history is browsable, but cannot promise native-frame adjacency.
  bool frame_buffer_contiguous_ = true;
  bool pipeline_needs_realign_ = false;

  // Frames taken off the front of frames_ by backward steps, oldest first.  A
  // backward step rewinds the browse buffer but not the decode pipeline, so the
  // pipeline stays ahead of the display by exactly this many frames and its head
  // is not the frame that follows the displayed one.  Stepping forward again
  // hands these back instead of pulling from the pipeline.
  std::deque<AVFrameUniquePtr> stepped_back_frames_;

  AVFrameUniquePtr frame_{nullptr, avframe_deleter};

  int64_t first_pts_ = INT64_MIN;
  int64_t pts_ = 0;
  int64_t delta_pts_ = 0;
  int32_t previous_decoded_picture_number_ = -1;
  int32_t decoded_picture_number_ = 0;
  int64_t effective_time_shift_ = 0;

  sorted_flat_deque<int64_t> frame_duration_deque_;

  int last_filter_generation_ = -1;
  std::string last_filter_description_;
};

void VideoCompare::compare() {
  try {
#ifdef _DEBUG
    std::string previous_state;
#endif

    // Create SideState for all videos
    std::map<Side, SideState> side_states;
    for (const auto& pair : demuxers_) {
      const Side& side = pair.first;
      const auto& demuxer = pair.second;

      side_states.emplace(std::piecewise_construct, std::forward_as_tuple(side), std::forward_as_tuple(side, demuxer.get()));
    }

    SideState& left = side_states.at(LEFT);
    // Use active right video
    Side active_right = Side::Right(active_right_index_);
    SideState* right_ptr = &side_states.at(active_right);

    // The reference video, shown over both sides while its key is held.
    const SideState* ref_ptr = ref_side_.is_valid() ? &side_states.at(ref_side_) : nullptr;
    if (ref_ptr != nullptr) {
      display_->set_ref_frame_rate(ref_ptr->frame_rate_);
    }

    int frame_offset = 0;

    std::map<size_t, int64_t> per_right_step_shifts_av;  // right_index -> accumulated step offset in AV time, frozen when stepped

    // Record a step of the given right video, freezing it into AV time right away.
    // Converting on use instead would make the shift a function of the live
    // delta_pts_, and since the shift is subtracted from the PTS that delta_pts_ is
    // itself measured from, that closes a positive feedback loop with a gain of
    // (accumulated frames / frame_duration_deque_ size).  Callers that have both
    // frames on hand pass their exact PTS distance as frame_duration; only the
    // partial-seek path, which must pick a target before it knows where it lands,
    // has to fall back on the delta_pts_ average.
    auto apply_right_step_offset = [&](const size_t right_index, const int64_t frames, const int64_t frame_duration) {
      per_right_step_shifts_av[right_index] += frames * frame_duration;
    };

    // The offset as a frame count, for reporting only.  Derived on demand rather
    // than counted alongside the AV time: the two drift apart wherever a frame
    // duration has to stand in for the real distance between frames, and the count
    // would then keep insisting the sides are apart when they are level.
    auto right_step_offset_in_frames = [&](const size_t right_index, const int64_t frame_duration) -> int64_t {
      return frame_duration > 0 ? std::llround(static_cast<double>(per_right_step_shifts_av[right_index]) / frame_duration) : 0;
    };

    // Compute the effective PTS time shift for a given right video index.
    auto compute_static_right_time_shift = [&](const size_t right_index) -> int64_t {
      return time_shift_offset_av_time_ + per_right_step_shifts_av[right_index];
    };

    // Restart one video's pipeline at a preceding keyframe. Shared decoding must
    // be disabled before waiting for a right decoder's stop cascade.
    auto seek_video_pipeline = [&](const Side& side, const float target_position) {
      // 0. Give this side its own decode.  The stop cascade awaited in step 2 is
      // propagated by the side's decoder thread, which stays parked for as long
      // as single_decoder_mode_ is set, so the wait would never complete.  A
      // partial seek always moves this right video off the left's position and
      // therefore cannot share the left's decoded frames anyway.
      if (single_decoder_mode_.exchange(false)) {
        // Dormant right demuxers still sit at the beginning of the file. Before
        // consuming their own queues, align them with their displayed frames.
        for (auto& pair : side_states) {
          if (pair.first.is_right()) {
            pair.second.pipeline_needs_realign_ = true;
          }
        }
      }

      // 1. Stop the packet queue to halt demuxing for this side
      packet_queues_[side]->stop();

      // 2. Wait for the pipeline cascade to complete (all downstream queues stop)
      while (!converted_frame_queues_[side]->is_stopped()) {
        decoded_frame_queues_[side]->empty();
        filtered_frame_queues_[side]->empty();
        converted_frame_queues_[side]->empty();
        sleep_for_ms(SLEEP_PERIOD_MS);
      }

      // 3. Final empty of all queues for this side
      packet_queues_[side]->empty();
      decoded_frame_queues_[side]->empty();
      filtered_frame_queues_[side]->empty();
      converted_frame_queues_[side]->empty();

      // 4. Flush decoder and reinit filter graph
      video_decoders_[side]->flush();
      video_filterers_[side]->reinit();

      // 5. Seek the demuxer to the target position
      demuxers_[side]->seek(target_position, true);

      // 6. Restart all queues for this side
      packet_queues_[side]->restart();
      decoded_frame_queues_[side]->restart();
      filtered_frame_queues_[side]->restart();
      converted_frame_queues_[side]->restart();
      side_states.at(side).pipeline_needs_realign_ = false;
    };

    // Decode from a keyframe to a raw PTS, retaining contiguous native history.
    auto partial_seek_video = [&](const Side& side, SideState& right_state, const int64_t target_raw_pts, const int64_t effective_shift, const float target_position) -> bool {
      seek_video_pipeline(side, target_position);

      // 7. Drain frames from keyframe to target, keeping up to frame_buffer_size_
      // frames so that subsequent backward steps can use the buffer instead of seeking.
      AVFrameUniquePtr candidate{nullptr, avframe_deleter};
      std::deque<AVFrameUniquePtr> drain_frames;

      while (converted_frame_queues_[side]->pop(candidate)) {
        const bool reached_target = (candidate->pts >= target_raw_pts);

        // Collect frames: push newest to front, trim oldest from back
        drain_frames.push_front(std::move(candidate));
        if (drain_frames.size() > frame_buffer_size_) {
          drain_frames.pop_back();
        }

        if (reached_target) {
          break;
        }
      }

      if (!drain_frames.empty()) {
        // drain_frames[0] = target frame, [1] = one before target, etc.
        right_state.pts_ = drain_frames[0]->pts;
        right_state.effective_time_shift_ = side.is_right() ? effective_shift + playback_timing::calculate_dynamic_time_shift(time_shift_.multiplier, drain_frames[0]->pts, true) : 0;
        right_state.pts_ -= right_state.effective_time_shift_;
        right_state.previous_decoded_picture_number_ = -1;
        right_state.decoded_picture_number_ = 1;
        right_state.frame_ = nullptr;

        // Replace frame buffer with collected drain frames.  The pipeline is now
        // aligned with the target, so any frames set aside by earlier backward
        // steps describe a position that no longer exists.
        right_state.frames_ = std::move(drain_frames);
        right_state.frame_buffer_contiguous_ = true;
        right_state.stepped_back_frames_.clear();

        // Reset frame offset so display shows the new frame
        frame_offset = 0;
        return true;
      }
      return false;
    };

    auto partial_seek_right_video = [&](const Side& side, SideState& state, const int64_t effective_shift, const float target_position) {
      return partial_seek_video(side, state, left.pts_ + effective_shift, effective_shift, target_position);
    };

    auto refresh_step_timing = [&](SideState& state) {
      if (state.frames_.empty()) {
        return;
      }
      const int64_t raw_pts = state.frames_.front()->pts;
      state.effective_time_shift_ = state.side_.is_right()
          ? compute_static_right_time_shift(state.side_.right_index()) + playback_timing::calculate_dynamic_time_shift(time_shift_.multiplier, raw_pts, true)
          : 0;
      state.pts_ = raw_pts - state.effective_time_shift_;
      state.frame_ = nullptr;
      // A rewind is not a consecutive decoded frame duration sample.
      state.previous_decoded_picture_number_ = -1;
    };

    // Rewind by decoded frame count, never by an estimated timestamp. The estimate
    // only chooses where decoding starts; the last N frames before the current
    // PTS decide the result, including for long GOPs and variable frame durations.
    auto rewind_video = [&](SideState& state, const int count, const bool force_decode) {
      if (state.frames_.empty() || count <= 0) {
        return;
      }
      const int64_t current_pts = state.frames_.front()->pts;
      if (!force_decode && state.frame_buffer_contiguous_ && static_cast<size_t>(count) < state.frames_.size()) {
        for (int i = 0; i < count; ++i) {
          state.stepped_back_frames_.push_front(std::move(state.frames_.front()));
          state.frames_.pop_front();
        }
        return;
      }
      if (!force_decode && current_pts == state.first_pts_) {
        return;
      }

      const int64_t first_pts = state.first_pts_ == INT64_MIN ? 0 : state.first_pts_;
      int64_t lookback = playback_timing::normalized_delta(state.delta_pts_) * (static_cast<int64_t>(count) + 1);
      for (;;) {
        const int64_t start_pts = std::max(first_pts, current_pts - lookback);
        seek_video_pipeline(state.side_, start_pts * AV_TIME_TO_SEC + state.start_time_);
        std::deque<AVFrameUniquePtr> history;
        AVFrameUniquePtr candidate{nullptr, avframe_deleter};
        while (converted_frame_queues_[state.side_]->pop(candidate)) {
          if (candidate->pts >= current_pts) {
            break;
          }
          history.push_front(std::move(candidate));
          if (history.size() > frame_buffer_size_ + static_cast<size_t>(count)) {
            history.pop_back();
          }
        }
        if (history.size() < static_cast<size_t>(count) && start_pts > first_pts) {
          lookback = std::min(current_pts - first_pts, lookback * 2);
          continue;
        }

        state.stepped_back_frames_.clear();
        if (history.empty()) {
          // At the start, keep the current frame and leave the pipeline after it.
          break;
        }
        if (candidate != nullptr) {
          state.stepped_back_frames_.push_back(std::move(candidate));
        }
        const size_t actual_count = std::min(static_cast<size_t>(count), history.size());
        for (size_t i = 1; i < actual_count; ++i) {
          state.stepped_back_frames_.push_front(std::move(history.front()));
          history.pop_front();
        }
        while (history.size() > frame_buffer_size_) {
          history.pop_back();
        }
        state.frames_ = std::move(history);
        state.frame_buffer_contiguous_ = true;
        break;
      }
    };

    auto align_pending_pipeline = [&](SideState& state) {
      if (!state.pipeline_needs_realign_ || state.frames_.empty()) {
        return;
      }
      const int64_t current_pts = state.frames_.front()->pts;
      // Rebuild the exact predecessor, then replay the current frame. Seeking
      // straight to its PTS can land after leading B-frames of an open GOP.
      rewind_video(state, 1, true);
      if (state.frames_.front()->pts < current_pts && !state.stepped_back_frames_.empty()) {
        if (state.frames_.size() >= frame_buffer_size_) {
          state.frames_.pop_back();
        }
        state.frames_.push_front(std::move(state.stepped_back_frames_.front()));
        state.stepped_back_frames_.pop_front();
      }
      refresh_step_timing(state);
    };

    int forward_navigate_frames = 0;

    bool auto_loop_triggered = false;

    const int max_digits = std::log10(frame_buffer_size_) + 1;
    const std::string frame_offset_format_str = string_sprintf("%%s%%0%dd/%%0%dd%%s", max_digits, max_digits);

    // for refreshing the display only
    Timer display_refresh_timer;
    sorted_flat_deque<uint32_t> refresh_time_deque(8);

    // for the full cycle
    Timer full_cycle_timer;
    sorted_flat_deque<uint32_t> full_cycle_time_deque(NOMINAL_FPS_UPDATE_RATE_US / 1000);

    std::string previous_frame_combo_tag;
    int32_t unique_frame_combo_tags_processed = 0;
    std::string fps_message = "Gathering stats... hold onto your pixels!";

    double next_refresh_at = 0;

    const bool log_event_routing = env_flag_enabled("VIDEO_COMPARE_LOG_EVENT_ROUTING");
    const bool log_frame_state = env_flag_enabled("VIDEO_COMPARE_LOG_FRAME_STATE");
    bool frame_state_requested = false;
    bool was_playing = false;

    for (uint64_t frame_number = 0;; ++frame_number) {
      // Set FPS message if needed
      if (display_->get_show_fps()) {
        display_->set_pending_message(fps_message);
      }

      full_cycle_timer.update();

      // Event model:
      // - Only *one* place pumps SDL events (this main loop).
      // - Scope windows may consume events.
      // - Destruction is deferred: scope windows set close_requested_ and are destroyed later by reconcile().
      display_->begin_input_frame();
      SDL_Event event;
      while (SDL_PollEvent(&event) != 0) {
        display_->mark_input_received();

        const uint32_t wid = SDLEventInfo::window_id(event);
        const bool consumed_by_scope = scope_manager_->handle_event(event);
        if (!consumed_by_scope) {
          display_->handle_event(event);
          if (log_frame_state && event.type == SDL_KEYDOWN && event.key.keysym.sym == SDLK_x && (event.key.keysym.mod & KMOD_SHIFT)) {
            frame_state_requested = true;
          }
        }

        if (log_event_routing) {
          std::cerr << "[event] type=" << SDLEventInfo::type_name(event.type) << " (" << event.type << ")"
                    << " windowID=" << wid << " -> " << (consumed_by_scope ? "scope" : "display") << std::endl;
        }
      }

      // Handle scope windows
      const SDL_Rect roi = display_->get_visible_roi_in_single_frame_coordinates();
      const ScopeWindow::Roi scope_window_roi{roi.x, roi.y, roi.w, roi.h};

      for (const auto type : ScopeWindow::all_types()) {
        if (display_->get_toggle_scope_window_requested(type)) {
          const bool opened = scope_manager_->request_toggle(type);
          if (opened) {
            // Ensure the main window retains keyboard focus after opening a scope
            display_->focus_main_window();
            scope_update_state_.reset();
          }
        }
      }

      scope_manager_->set_roi(scope_window_roi);
      scope_manager_->reconcile();
      if (scope_manager_->has_fatal_error()) {
        throw std::runtime_error(scope_manager_->fatal_error_message());
      }
      if (scope_manager_->consume_refresh_request()) {
        scope_update_state_.reset();
      }

      if (!keep_running()) {
        break;
      }

#ifdef _DEBUG
      if ((frame_number % 100) == 0) {
        dump_debug_info(frame_number, right_ptr->effective_time_shift_, refresh_time_deque.average());
      }
#endif

      // Helper: show stepping notification on both the on-screen overlay and the terminal.
      // Uses set_pending_message (always shown on-screen) instead of notify_user
      // (which suppresses the overlay in windowed mode).
      auto notify_step = [&](const std::string& message) {
        display_->set_pending_message(message);
        std::cout << message << std::endl;
      };

      const int format_conversion_sws_flags = determine_sws_flags(display_->get_fast_input_alignment());
      // Update active right video index from display and switch if changed
      size_t new_active_index = display_->get_active_right_index();
      if (new_active_index != active_right_index_) {
        active_right_index_ = new_active_index;
        active_right = Side::Right(active_right_index_);
        right_ptr = &side_states.at(active_right);

        display_->update_right_video(right_video_info_[active_right].file_name, right_video_info_[active_right].metadata);
        scope_update_state_.reset();
      }
      // Update format converter flags for all videos
      for (auto& pair : format_converters_) {
        pair.second->set_pending_flags(format_conversion_sws_flags);
      }

      // Allow 50 ms of lag without resetting timer (and ticking playback)
      if (display_->get_tick_playback() || (display_->get_possibly_tick_playback() && (timer_->us_until_target() < -50000))) {
        timer_->reset();
      }

      const int frame_navigation_delta = display_->get_frame_navigation_delta();

      // Positive delta means "decode N next frames" (shift+D).
      if (frame_navigation_delta > 0) {
        forward_navigate_frames += frame_navigation_delta;
      }

      float seek_relative = display_->get_seek_relative();
      bool seek_from_start = display_->get_seek_from_start();

      const int step_right_frames = display_->get_step_right_frames();

      bool skip_update = false;

      // Commit the frame actually being browsed before any decode-level step.
      if (frame_offset > 0 && (frame_navigation_delta != 0 || step_right_frames != 0 || display_->get_step_ref_frames() != 0 || display_->get_single_side_seek_seconds() >= 0.0F)) {
        const int browsed_offset = frame_offset;
        for (auto& pair : side_states) {
          auto& state = pair.second;
          const int offset = std::min(browsed_offset, static_cast<int>(state.frames_.size()) - 1);
          for (int i = 0; i < offset; ++i) {
            state.stepped_back_frames_.push_front(std::move(state.frames_.front()));
            state.frames_.pop_front();
          }
          if (!state.frame_buffer_contiguous_ && !state.frames_.empty()) {
            // Rebuild missing native successors before stepping from a browsed PTS.
            state.pipeline_needs_realign_ = true;
            align_pending_pipeline(state);
          }
          refresh_step_timing(state);
        }
        frame_offset = 0;
      }

      if (frame_navigation_delta < 0) {
        const int count = -frame_navigation_delta;
        // If shared decoding has to split, reposition every pipeline, including
        // the dormant right decoders, so replay cannot restart them at frame 0.
        const bool split_decode = single_decoder_mode_ && std::any_of(side_states.begin(), side_states.end(), [&](const auto& pair) {
          return !pair.second.frame_buffer_contiguous_ || pair.second.frames_.size() <= static_cast<size_t>(count);
        });
        for (auto& pair : side_states) {
          rewind_video(pair.second, count, split_decode);
          refresh_step_timing(pair.second);
        }
        frame_offset = 0;
        forward_navigate_frames = 0;
        skip_update = true;
        timer_->reset();
      }

      // Step (+/-) or re-level (Ctrl+0) one video against the left: the active
      // right video normally, the reference while Q is held.  Each keeps its
      // own offset, so stepping one never moves the other.
      auto step_video = [&](const Side& step_side, const int step_frames, const bool reset_offset) {
        SideState* const target = &side_states.at(step_side);
        const size_t step_index = step_side.right_index();
        const std::string name = (step_side == ref_side_) ? std::string("Ref") : string_sprintf("Right #%zu", step_index + 1);
        // this video's own frame duration, so the reference steps by its own frames
        const int64_t target_delta = playback_timing::normalized_delta(target->delta_pts_);

        // --- forward stepping (+ key) ---
        if (step_frames > 0 && !display_->get_play()) {
          int frames_stepped = 0;

          for (int i = 0; i < step_frames; i++) {
            AVFrameUniquePtr stepped_frame{nullptr, avframe_deleter};

            if (target->stepped_back_frames_.empty()) {
              align_pending_pipeline(*target);
            }
            if (!target->stepped_back_frames_.empty()) {
              // Undo an earlier backward step from its set-aside frames.  The pipeline
              // still sits where that step left it, so its head is not the frame that
              // follows the displayed one and must not be used here.
              stepped_frame = std::move(target->stepped_back_frames_.front());
              target->stepped_back_frames_.pop_front();
            } else if (single_decoder_mode_ && !converted_frame_queues_[step_side]->try_pop(stepped_frame)) {
              // In single decoder mode this video has no pipeline of its own: its frames
              // arrive through the left decoder's fan-out, which stalls while paused once
              // the left pipeline fills up.  So once the frames already in flight have
              // been consumed the queue never refills and the pop below would block
              // forever; give the video its own pipeline instead.  Seeking is deferred
              // to here rather than done up front because it re-decodes from the
              // preceding keyframe, and partial_seek_right_video clears the mode, so the
              // cost is paid at most once and only if stepping runs past the buffer.
              const int64_t effective_shift = compute_static_right_time_shift(step_index);
              const float right_target_position = left.pts_ * AV_TIME_TO_SEC + target->start_time_ + effective_shift * AV_TIME_TO_SEC;
              partial_seek_right_video(step_side, *target, effective_shift, right_target_position);
            }

            if (stepped_frame != nullptr || converted_frame_queues_[step_side]->pop(stepped_frame)) {
              target->decoded_picture_number_++;

              // Move the offset by the distance between the frame being replaced and
              // the one replacing it, which is exact, rather than by delta_pts_: that
              // is a rolling average a single irregular interval can skew, and since
              // the offset is frozen when the step is taken it would keep the error.
              const int64_t replaced_pts = target->frames_.empty() ? stepped_frame->pts : target->frames_[0]->pts;
              apply_right_step_offset(step_index, 1, stepped_frame->pts - replaced_pts);
              frames_stepped++;

              // Store every stepped frame, not just the one the loop ends on: the
              // browse buffer and the backward fast path both take adjacent entries
              // to be exactly one frame apart.
              if (target->frames_.size() >= frame_buffer_size_) {
                target->frames_.pop_back();
              }
              target->frames_.push_front(std::move(stepped_frame));
            } else {
              // Queue empty — cannot step further forward
              break;
            }
          }

          if (frames_stepped > 0 && !target->frames_.empty()) {
            // Compute effective time shift for the stepped video
            const int64_t static_shift = compute_static_right_time_shift(step_index);
            target->effective_time_shift_ = static_shift + playback_timing::calculate_dynamic_time_shift(time_shift_.multiplier, target->frames_[0]->pts, true);

            // Update PTS only — do NOT update delta_pts_ here because the time-shifted
            // PTS difference (≈0 for CFR) is not the actual frame duration.  Corrupting
            // delta_pts_ shrinks the sync tolerance and causes both sides to pop.
            target->pts_ = target->frames_[0]->pts - target->effective_time_shift_;

            // Reset frame offset so display shows the newly stepped frame
            frame_offset = 0;

            // Notify user
            const int64_t total_offset = right_step_offset_in_frames(step_index, target_delta);
            if (frames_stepped < step_frames) {
              notify_step(string_sprintf("%s: %s%lld frames (reached end)",
                name.c_str(),
                total_offset > 0 ? "+" : "",
                static_cast<long long>(total_offset)));
            } else {
              notify_step(string_sprintf("%s: %s%lld frames",
                name.c_str(),
                total_offset > 0 ? "+" : "",
                static_cast<long long>(total_offset)));
            }
          } else {
            // Could not step at all — already at the end
            notify_step(string_sprintf("%s: reached end of video", name.c_str()));
          }

          skip_update = true;
        }

        // --- backward stepping (- key) ---
        if (step_frames < 0 && !display_->get_play()) {
          const int64_t old_front_pts = target->frames_.empty() ? INT64_MIN : target->frames_.front()->pts;
          rewind_video(*target, -step_frames, false);
          const int64_t new_front_pts = target->frames_.empty() ? INT64_MIN : target->frames_.front()->pts;
          if (old_front_pts != INT64_MIN && new_front_pts != INT64_MIN) {
            // Freeze the actual decoded distance, including irregular intervals
            // and clamping at the first frame, into this video's own offset.
            apply_right_step_offset(step_index, 1, new_front_pts - old_front_pts);
            refresh_step_timing(*target);
            frame_offset = 0;
            if (new_front_pts != old_front_pts) {
              const int64_t total_offset = right_step_offset_in_frames(step_index, target_delta);
              notify_step(string_sprintf("%s: %s%lld frames%s", name.c_str(),
                  total_offset > 0 ? "+" : "", static_cast<long long>(total_offset),
                  new_front_pts == target->first_pts_ ? " (reached start)" : ""));
            } else if (new_front_pts == target->first_pts_) {
              notify_step(string_sprintf("%s: reached start of video", name.c_str()));
            }
          }

          skip_update = true;
        }

        // Handle Ctrl+0 reset of this video's offset
        if (reset_offset) {
          // The AV-time offset decides, not the frame count beside it: the count is
          // derived through a frame duration wherever a step could not measure the
          // real distance, so it can read zero while the side is still shifted.
          if (per_right_step_shifts_av[step_index] != 0) {
            per_right_step_shifts_av[step_index] = 0;

            // Trigger a partial seek to re-sync this video with left's position
            const int64_t effective_shift = compute_static_right_time_shift(step_index);
            const float right_target_position = left.pts_ * AV_TIME_TO_SEC + target->start_time_ + effective_shift * AV_TIME_TO_SEC;
            partial_seek_right_video(step_side, *target, effective_shift, right_target_position);

            notify_step(string_sprintf("%s: offset reset", name.c_str()));
          }
        }
      };

      step_video(active_right, step_right_frames, display_->get_reset_right_offset());
      if (ref_side_.is_valid()) {
        step_video(ref_side_, display_->get_step_ref_frames(), display_->get_reset_ref_offset());
      }

      // Blink-mode click: seek only the side on screen and keep the other on its
      // current frame.  The resulting distance goes into the active right video's
      // step offset (or every right's, when the left moves), so playback, +/- and
      // Ctrl+0 treat it like any other stepped offset.
      const float single_side_seek_seconds = display_->get_single_side_seek_seconds();
      if (single_side_seek_seconds >= 0.0F) {
        // Choose the step offset that puts this right video's displayed raw PTS
        // level with the left's current PTS.
        auto level_right_with_left = [&](SideState& rs, const int64_t raw_pts) {
          const size_t index = rs.side_.right_index();
          per_right_step_shifts_av[index] = raw_pts - playback_timing::calculate_dynamic_time_shift(time_shift_.multiplier, raw_pts, true) - left.pts_ - time_shift_offset_av_time_;
          refresh_step_timing(rs);
        };
        // Land on the first frame decoded after the preceding keyframe, as the
        // global click seek does, instead of decoding on to the exact time: that
        // runs every frame of the GOP through the filters and converter while the
        // window is frozen, close to half a second for a 10 s 1080p GOP.  The
        // offset is frozen to the frame actually reached, and +/- refine it.
        constexpr int64_t kFirstDecodedFrame = INT64_MIN;

        if (display_->get_single_side_seek_left()) {
          std::map<Side, int64_t> right_raw_pts;
          for (const auto& pair : side_states) {
            if (pair.first.is_right() && !pair.second.frames_.empty()) {
              right_raw_pts[pair.first] = pair.second.frames_.front()->pts;
            }
          }
          if (partial_seek_video(LEFT, left, kFirstDecodedFrame, 0, single_side_seek_seconds + left.start_time_)) {
            for (const auto& pair : right_raw_pts) {
              level_right_with_left(side_states.at(pair.first), pair.second);
            }
            notify_step(string_sprintf("Left seeked to %s, right videos held", format_position(left.pts_ * AV_TIME_TO_SEC, true).c_str()));
          } else {
            notify_step("Left: unable to seek there");
          }
        } else {
          SideState& rs = *right_ptr;
          const size_t index = active_right.right_index();
          // Placeholder until the landed frame is known; level_right_with_left
          // replaces it.
          const int64_t static_shift = static_cast<int64_t>(static_cast<double>(single_side_seek_seconds) / AV_TIME_TO_SEC) - left.pts_;
          if (partial_seek_video(active_right, rs, kFirstDecodedFrame, static_shift, single_side_seek_seconds + rs.start_time_) && !rs.frames_.empty()) {
            // Freeze the offset to the frame actually reached, not the requested time.
            level_right_with_left(rs, rs.frames_.front()->pts);
            const int64_t offset_frames = right_step_offset_in_frames(index, playback_timing::normalized_delta(rs.delta_pts_));
            notify_step(string_sprintf("Right #%zu seeked to %s, left held (%s%lld frames)", index + 1, format_position(rs.frames_.front()->pts * AV_TIME_TO_SEC, true).c_str(),
                                       offset_frames > 0 ? "+" : "", static_cast<long long>(offset_frames)));
          } else {
            notify_step(string_sprintf("Right #%zu: unable to seek there", index + 1));
          }
        }
        frame_offset = 0;
        forward_navigate_frames = 0;
        skip_update = true;
        timer_->reset();
      }

      // When resuming playback after per-right stepping in single decoder mode,
      // a stepped right video has no pipeline of its own: its frames would come
      // from the left's fan-out, at the left's position.  Re-align it so it
      // decodes from its own position.
      //
      // With separate decoders nothing needs doing, and the re-align would cost
      // a decode from the preceding keyframe on every resume (~250-400 ms on
      // long-GOP 1080p).  Each side's pipeline already continues right after
      // what it shows: forward steps pop from it in order, backward steps leave
      // their frames in stepped_back_frames_, which pop_frame hands back before
      // touching the pipeline, and a buffer left non-contiguous is flagged
      // pipeline_needs_realign_ and fixed by pop_frame's align_pending_pipeline.
      {
        const bool now_playing = display_->get_play();
        if (now_playing && !was_playing && single_decoder_mode_) {
          for (auto& shift_pair : per_right_step_shifts_av) {
            const Side side = Side::Right(shift_pair.first);
            SideState& rs = side_states.at(side);

            // Steps that cancel out still leave the pipeline ahead of the display
            // by the number of frames a backward step set aside, so a zero offset
            // on its own does not mean the side is aligned.  Test the AV-time
            // offset rather than the frame count, which is an estimate wherever a
            // step could not measure the real distance between two frames.
            if (shift_pair.second == 0 && rs.stepped_back_frames_.empty()) {
              continue;
            }

            const int64_t eff = compute_static_right_time_shift(shift_pair.first);
            const float target = left.pts_ * AV_TIME_TO_SEC + rs.start_time_ + eff * AV_TIME_TO_SEC;
            partial_seek_right_video(side, rs, eff, target);
          }
        }
        was_playing = now_playing;
      }

      // handle pending crop request / crop copy / crop clear
      const bool force_seek_current_position = handle_pending_crop_request(active_right) || handle_pending_crop_copy() || handle_pending_crop_clear();

      // if seeking is required, drain packet and frame queues
      if ((seek_relative != 0.0F) || force_seek_current_position) {

        ready_to_seek_.reset_all();
        seeking_ = true;

        // drain packet and frame queues
        for (auto& pair : packet_queues_) {
          pair.second->stop();
          pair.second->empty();
        }

        auto empty_frame_queues = [&]() {
          for (auto& pair : decoded_frame_queues_) {
            pair.second->empty();
          }
          for (auto& pair : filtered_frame_queues_) {
            pair.second->empty();
          }
          for (auto& pair : converted_frame_queues_) {
            pair.second->empty();
          }
        };

        while (!ready_to_seek_.all_are_idle()) {
          empty_frame_queues();
          sleep_for_ms(SLEEP_PERIOD_MS);
#ifdef _DEBUG
          dump_debug_info(frame_number, right_ptr->effective_time_shift_, refresh_time_deque.average());
#endif
        }

        // empty the frame queues one last time
        empty_frame_queues();

        // update decoder mode.  Every right side's pipeline hangs on this, so the
        // active one's offset alone cannot decide it: a right video left shifted by
        // an earlier step would be parked while still expecting its own frames.
        int64_t max_abs_right_time_shift = 0;

        for (auto& pair : side_states) {
          if (pair.first.is_right()) {
            max_abs_right_time_shift = std::max<int64_t>(max_abs_right_time_shift, std::llabs(compute_static_right_time_shift(pair.first.right_index())));
          }
        }

        update_decoder_mode(max_abs_right_time_shift);

        // consume filter changes
        consume_filter_changes();

        // reinit filter graphs
        for (auto& pair : video_filterers_) {
          pair.second->reinit();
        }

        // Recalculate canvas from the conversion-size policy. Explicit WxH stays fixed;
        // max follows current filterer destinations, as before.
        const auto dims = calculate_canvas_dimensions(config_, video_filterers_);
        const bool dims_changed = (dims.first != canvas_width_) || (dims.second != canvas_height_);
        canvas_width_ = dims.first;
        canvas_height_ = dims.second;

        // Recreate converters/display only when the canvas size changed (same gate as before).
        if (dims_changed) {
          recreate_format_converters(format_conversion_sws_flags);
          display_->reinitialize_video_dimensions(static_cast<unsigned>(canvas_width_), static_cast<unsigned>(canvas_height_));
        }

        playback_seek::SeekRequest seek_request;
        seek_request.seek_relative = seek_relative;
        seek_request.seek_from_start = seek_from_start;
        seek_request.force_seek_current_position = force_seek_current_position;
        seek_request.all_sides_multi_frame =
            std::all_of(media_frame_detection_states_.cbegin(), media_frame_detection_states_.cend(), [](const auto& kv) { return kv.second.cardinality.load(std::memory_order_relaxed) == MediaFrameCardinality::MultiFrame; });
        // right videos are stepped one by one by partial seeks, never by a global seek
        seek_request.shift_right_frames = 0;
        seek_request.shortest_duration = shortest_duration_;
        seek_request.left_pts = left.pts_;
        seek_request.unadjusted_static_right_time_shift = time_shift_offset_av_time_;
        seek_request.time_shift_multiplier = time_shift_.multiplier;
        seek_request.left.start_time = left.start_time_;
        seek_request.left.first_pts = left.first_pts_;
        seek_request.left.delta_pts = left.delta_pts_;
        seek_request.left.single_frame = media_frame_detection_states_.at(LEFT).cardinality.load(std::memory_order_relaxed) == MediaFrameCardinality::SingleFrame;

        for (const auto& pair : side_states) {
          if (!pair.first.is_right()) {
            continue;
          }

          playback_seek::SeekSideInput right_input;
          right_input.start_time = pair.second.start_time_;
          right_input.first_pts = pair.second.first_pts_;
          right_input.delta_pts = pair.second.delta_pts_;
          right_input.single_frame = media_frame_detection_states_.at(pair.first).cardinality.load(std::memory_order_relaxed) == MediaFrameCardinality::SingleFrame;
          right_input.step_time_shift = per_right_step_shifts_av[pair.first.right_index()];
          seek_request.rights.push_back(right_input);
        }

        const playback_seek::SeekPlan seek_plan = playback_seek::plan_seek(seek_request);

        // Seek all right videos and track failures
        bool seek_failed = false;
        size_t right_plan_index = 0;

        for (auto& pair : side_states) {
          const Side& side = pair.first;

          if (side.is_right()) {
            const playback_seek::RightSeekTarget& right_target = seek_plan.rights[right_plan_index++];

#ifdef _DEBUG
            std::cout << "SEEK: next_right_position=" << (int)(right_target.target_position * 1000) << " (side=" << side.to_string() << "), backward=" << seek_plan.backward << std::endl;
#endif
            const bool right_seek_result = demuxers_[side]->seek(right_target.target_position, seek_plan.backward);
            if (!right_seek_result && !seek_plan.backward) {
              seek_failed = true;
            }
#ifdef _DEBUG
            std::cout << "Right seek result: " << right_seek_result << " - side: " << side.to_string() << std::endl;
#endif
          }
        }

#ifdef _DEBUG
        std::cout << "SEEK: next_left_position=" << (int)(seek_plan.left_target_position * 1000) << ", backward=" << seek_plan.backward << std::endl;
#endif
        const bool left_seek_result = demuxers_[LEFT]->seek(seek_plan.left_target_position, seek_plan.backward);
        if (!left_seek_result && !seek_plan.backward) {
          seek_failed = true;
        }
#ifdef _DEBUG
        std::cout << "Left seek result: " << left_seek_result << " - side: " << LEFT.to_string() << std::endl;
#endif

        // Restore all positions if any seek failed
        if (seek_failed) {
          display_->set_pending_message("Unable to seek past end of file");

          demuxers_[LEFT]->seek(seek_plan.left_restore_position, true);

          right_plan_index = 0;
          for (auto& pair : side_states) {
            const Side& side = pair.first;
            if (side.is_right()) {
              demuxers_[side]->seek(seek_plan.rights[right_plan_index++].restore_position, true);
            }
          }
        }

        seeking_ = false;

        // allow packet and frame queues to receive data again
        for (auto& pair : packet_queues_) {
          pair.second->restart();
        }
        for (auto& pair : decoded_frame_queues_) {
          pair.second->restart();
        }
        for (auto& pair : filtered_frame_queues_) {
          pair.second->restart();
        }
        for (auto& pair : converted_frame_queues_) {
          pair.second->restart();
        }

        auto pop_and_reset = [&](SideState& side_state, int64_t* effective_time_shift = nullptr) {
          converted_frame_queues_[side_state.side_]->pop(side_state.frame_);

          if (side_state.frame_ != nullptr) {
            side_state.pts_ = side_state.frame_->pts;

            // if the effective time shift is provided, update it and subtract it from the PTS
            if (effective_time_shift != nullptr) {
              *effective_time_shift += playback_timing::calculate_dynamic_time_shift(time_shift_.multiplier, side_state.frame_->pts, true);
              side_state.pts_ -= *effective_time_shift;
            }

            side_state.previous_decoded_picture_number_ = -1;
            side_state.decoded_picture_number_ = 1;

            side_state.frames_.clear();
            side_state.frame_buffer_contiguous_ = true;
            side_state.pipeline_needs_realign_ = false;
            side_state.stepped_back_frames_.clear();
          } else {
#ifdef _DEBUG
            std::cout << "Side state frame is nullptr: " << side_state.side_.to_string() << std::endl;
#endif
          }
        };

        pop_and_reset(left);

        // Reset all right videos after seek with per-video time shifts
        for (auto& pair : side_states) {
          const Side& side = pair.first;
          if (side.is_right()) {
            SideState& right_state = pair.second;

            right_state.effective_time_shift_ = playback_seek::compute_post_seek_static_right_time_shift(compute_static_right_time_shift(side.right_index()));
            pop_and_reset(right_state, &right_state.effective_time_shift_);
          }
        }

        // After seek, skip fetch/store so a failed next-frame pop cannot null the
        // post-seek frame before it is put back into the display buffer.
        skip_update = true;
      }

      bool store_frames = false;
      bool adjusting = false;

      // keep showing currently displayed frame for another iteration?
      const bool paused_forward_step = !display_->get_play() && forward_navigate_frames > 0;
      skip_update = skip_update || ((timer_->us_until_target() - refresh_time_deque.average()) > 0 && !paused_forward_step);
      const bool fetch_next_frame = display_->get_play() || (forward_navigate_frames > 0);

#ifdef _DEBUG
      // the tolerance the active pair is being adjusted against
      const int64_t min_delta = playback_timing::compute_min_delta(left.delta_pts_, right_ptr->delta_pts_);

      const std::string current_state = string_sprintf("left_pts=%5d, left_is_behind=%d, right_pts=%5d, right_is_behind=%d, min_delta=%5d, effective_right_time_shift=%5d", left.pts_ / 1000, playback_timing::is_behind(left.pts_, right_ptr->pts_, min_delta),
                                                       (right_ptr->pts_ + right_ptr->effective_time_shift_) / 1000, playback_timing::is_behind(right_ptr->pts_, left.pts_, min_delta), min_delta / 1000, right_ptr->effective_time_shift_ / 1000);

      if (current_state != previous_state) {
        std::cout << current_state << std::endl;
      }

      previous_state = current_state;
#endif
      auto pop_frame = [&](SideState& side_state) {
        // Hand back frames set aside by a backward step before touching the
        // pipeline, which that step left ahead of the displayed position.
        if (!side_state.stepped_back_frames_.empty()) {
          side_state.frame_ = std::move(side_state.stepped_back_frames_.front());
          side_state.stepped_back_frames_.pop_front();
          side_state.decoded_picture_number_++;

          return true;
        }

        align_pending_pipeline(side_state);
        const bool result = converted_frame_queues_[side_state.side_]->pop(side_state.frame_);

        if (result) {
          side_state.decoded_picture_number_++;
        }

        return result;
      };
      auto sync_frame_queue = [&](SideState& side_state, const SideState& other_side, const int64_t pair_min_delta) {
        if (playback_timing::is_behind(side_state.pts_, other_side.pts_, pair_min_delta)) {
          adjusting = true;

          pop_frame(side_state);
        }
      };

      // Sync left with all right videos.
      // Native frame steps must consume exactly one frame per video, even when
      // frame rates differ. Timestamp synchronization belongs to playback.
      if (fetch_next_frame && !skip_update && !paused_forward_step) {
        for (auto& pair : side_states) {
          if (pair.first.is_right()) {
            SideState& right_state = pair.second;

            // The tolerance belongs to the pair being compared, so derive it from
            // this right video's own frame duration.  Borrowing the active video's
            // would let a side with a shorter frame duration drift by the ratio
            // between the two before the catch-up fires.
            const int64_t pair_min_delta = playback_timing::compute_min_delta(left.delta_pts_, right_state.delta_pts_);

            sync_frame_queue(left, right_state, pair_min_delta);
            sync_frame_queue(right_state, left, pair_min_delta);
          }
        }
      }

      // handle regular playback only
      if (!skip_update && display_->get_buffer_play_loop_mode() == Display::Loop::Off) {
        if (!adjusting && fetch_next_frame) {
          // pop for all videos
          bool all_popped = true;

          for (auto& pair : side_states) {
            all_popped = all_popped && pop_frame(pair.second);
          }

          // if any of the videos are not popped, set the frame to nullptr and update the timer
          if (!all_popped) {
            for (auto& pair : side_states) {
              pair.second.frame_ = nullptr;
            }

            timer_->update();
          } else {
            store_frames = true;

            for (auto& pair : side_states) {
              if (pair.first.is_right()) {
                auto& side_state = pair.second;
                side_state.effective_time_shift_ = compute_static_right_time_shift(pair.first.right_index()) + playback_timing::calculate_dynamic_time_shift(time_shift_.multiplier, side_state.frame_->pts, true);
              }
            }

            // update timer for regular playback
            if (frame_number > 0) {
              const int64_t play_frame_delay = playback_timing::compute_frame_delay(left.frame_->pts - left.pts_, right_ptr->frame_->pts - right_ptr->pts_ - right_ptr->effective_time_shift_);

              const float pace_divisor = display_->get_play() ? display_->get_playback_speed_factor() : 1.0f;
              timer_->shift_target(static_cast<int64_t>(play_frame_delay / pace_divisor));
            } else {
              timer_->update();
            }

            // update first PTS for all videos
            for (auto& pair : side_states) {
              if (pair.second.first_pts_ == INT64_MIN) {
                pair.second.first_pts_ = pair.second.frame_->pts;
              }
            }
          }
        } else {
          timer_->reset();
        }
      }

      // for frame-accurate forward navigation, decrement counter when frame is stored in buffer
      if (store_frames && (forward_navigate_frames > 0)) {
        forward_navigate_frames--;
      }

      auto update_frame_timing = [](SideState& side_state, const int64_t& time_shift) {
        if (side_state.frame_ != nullptr) {
          // determine time-shifted PTS (note: new_pts only differs from frame->pts on the right side)
          const int64_t new_pts = side_state.frame_->pts - time_shift;

          if ((side_state.decoded_picture_number_ - side_state.previous_decoded_picture_number_) == 1) {
            // compute the average PTS delta in a rolling-window fashion
            const int64_t last_duration = new_pts - side_state.pts_;
            side_state.frame_duration_deque_.push_back(last_duration);
            side_state.delta_pts_ = side_state.frame_duration_deque_.average();
          }

          if (side_state.delta_pts_ > 0) {
            // use the average PTS delta for frame duration
            ffmpeg::frame_duration(side_state.frame_.get()) = side_state.delta_pts_;

            if (!side_state.frames_.empty() && side_state.frames_.back()->pts == side_state.first_pts_) {
              // update the duration of the first stored frame once the second frame has been decoded
              ffmpeg::frame_duration(side_state.frames_.back().get()) = side_state.delta_pts_;
            }
          } else {
            side_state.delta_pts_ = ffmpeg::frame_duration(side_state.frame_.get());
          }

          side_state.pts_ = new_pts;
          side_state.previous_decoded_picture_number_ = side_state.decoded_picture_number_;
        }
      };

      update_frame_timing(left, 0);

      for (auto& pair : side_states) {
        const Side& side = pair.first;
        if (side.is_right()) {
          SideState& right_state = pair.second;
          update_frame_timing(right_state, right_state.effective_time_shift_);
        }
      }

      auto manage_frame_buffer = [&](SideState& side_state) {
        auto& frame = side_state.frame_;
        auto& frames = side_state.frames_;

        if (store_frames) {
          if (frames.size() >= frame_buffer_size_) {
            frames.pop_back();
          }
          frames.push_front(std::move(frame));
        } else if (frame != nullptr) {
          if (!frames.empty()) {
            if (frame->pts != frames.front()->pts) {
              side_state.frame_buffer_contiguous_ = false;
            }
            frames.front() = std::move(frame);
          } else {
            frames.push_front(std::move(frame));
          }
        }
      };

      manage_frame_buffer(left);

      for (auto& pair : side_states) {
        const Side& side = pair.first;
        if (side.is_right()) {
          SideState& right_state = pair.second;
          manage_frame_buffer(right_state);
        }
      }

      bool all_stopped = true;
      for (auto& pair : converted_frame_queues_) {
        all_stopped = all_stopped && pair.second->is_stopped();
      }

      const bool no_activity = !skip_update && !adjusting && !store_frames;
      const bool end_of_file = no_activity && all_stopped;
      const bool buffer_is_full = left.frames_.size() == frame_buffer_size_ && right_ptr->frames_.size() == frame_buffer_size_;

      // If we're frame-stepping and hit EOF, stop trying to fetch more frames.
      if (end_of_file && (forward_navigate_frames > 0) && !display_->get_play()) {
        forward_navigate_frames = 0;
      }

      const int last_common_frame_index = static_cast<int>(std::min(left.frames_.size(), right_ptr->frames_.size()) - 1);

      frame_offset = playback_navigation::adjusted_frame_offset(frame_offset, display_->get_frame_buffer_offset_delta(), last_common_frame_index);

      bool ui_refresh_performed = false;

      if (frame_offset >= 0 && !left.frames_.empty() && !right_ptr->frames_.empty()) {
        const bool is_playback_in_sync = playback_timing::is_in_sync(left.pts_, right_ptr->pts_, left.delta_pts_, right_ptr->delta_pts_);

        // reduce refresh rate to 10 Hz for faster re-syncing
        const bool skip_refresh = !is_playback_in_sync && display_refresh_timer.us_until_target() > -RESYNC_UPDATE_RATE_US;

        if (!skip_refresh) {
          const auto& left_frames_ref = !display_->get_swap_left_right() ? left.frames_ : right_ptr->frames_;
          const auto& right_frames_ref = !display_->get_swap_left_right() ? right_ptr->frames_ : left.frames_;

          const auto left_display_frame = left_frames_ref[frame_offset].get();
          const auto right_display_frame = right_frames_ref[frame_offset].get();

          display_->set_frame_rates(!display_->get_swap_left_right() ? left.frame_rate_ : right_ptr->frame_rate_, !display_->get_swap_left_right() ? right_ptr->frame_rate_ : left.frame_rate_);
          const auto left_state_frame = left.frames_[frame_offset].get();
          const auto right_state_frame = right_ptr->frames_[frame_offset].get();

          auto refresh_from_frame_if_changed = [&](SideState& side_state, const AVFrame* frame) {
            const int frame_filter_generation = FrameMetadata::get_filter_generation(frame);

            // Use filter generation as a cheap dirty bit and skip string work for unchanged frames.
            if (frame_filter_generation < 0 || frame_filter_generation == side_state.last_filter_generation_) {
              return false;
            }

            const std::string frame_filters = FrameMetadata::get_resolved_filters(frame);
            if (frame_filters.empty()) {
              return false;
            }

            refresh_side_filter_metadata(side_state.side_, frame_filters);

            side_state.last_filter_generation_ = frame_filter_generation;
            side_state.last_filter_description_ = frame_filters;

            return true;
          };

          bool metadata_changed = false;
          metadata_changed = refresh_from_frame_if_changed(left, left_state_frame) || metadata_changed;
          metadata_changed = refresh_from_frame_if_changed(*right_ptr, right_state_frame) || metadata_changed;

          // Rebuild metadata overlay only when at least one side's filter metadata actually changed.
          if (metadata_changed) {
            display_->update_metadata(left_video_metadata_, right_video_info_[active_right].metadata);
          }

          // count the number of unique in-sync video frame combinations processed
          if (is_playback_in_sync) {
            const std::string frame_combo_tag = FrameMetadata::require_key(left_display_frame) + "|" + FrameMetadata::require_key(right_display_frame);

            if (frame_combo_tag != previous_frame_combo_tag) {
              unique_frame_combo_tags_processed++;
              previous_frame_combo_tag = frame_combo_tag;
            }
          }

          // conditionally refresh display in an attempt to keep up with the target playback speed
          const uint64_t next_refresh_frame_number = lrintf(next_refresh_at);

          if (frame_number >= next_refresh_frame_number) {
            std::string prefix_str, suffix_str;

            // add [] to the current / total browsable string when in sync
            if (fetch_next_frame && is_playback_in_sync) {
              prefix_str = "[";
              suffix_str = "]";
            }

            const std::string current_total_browsable = string_sprintf(frame_offset_format_str.c_str(), prefix_str.c_str(), frame_offset + 1, last_common_frame_index + 1, suffix_str.c_str());

            // conditionally update the display; otherwise, sleep to conserve resources
            display_refresh_timer.update();

            // Provide all right video frames for crop preview
            {
              std::vector<const AVFrame*> all_right_frames;
              for (size_t i = 0; i < right_video_info_.size(); i++) {
                const Side side = Side::Right(i);
                const auto it = side_states.find(side);
                if (it != side_states.end() && frame_offset >= 0 &&
                    frame_offset < static_cast<int>(it->second.frames_.size()) &&
                    it->second.frames_[frame_offset] != nullptr) {
                  all_right_frames.push_back(it->second.frames_[frame_offset].get());
                } else {
                  all_right_frames.push_back(nullptr);
                }
              }
              display_->set_all_right_frames(all_right_frames);
            }

            // Stepping the reference on its own can leave it fewer buffered frames than the others until playback refills them.
            const AVFrame* ref_display_frame = nullptr;
            if (ref_ptr != nullptr && frame_offset < static_cast<int>(ref_ptr->frames_.size())) {
              ref_display_frame = ref_ptr->frames_[frame_offset].get();
            }

            if (display_->possibly_refresh(left_display_frame, right_display_frame, current_total_browsable, ref_display_frame)) {
              // Energy-saving gating for scope windows
              const auto scope_sample = ScopeUpdateState::capture(left_display_frame, right_display_frame, scope_window_roi, display_->get_swap_left_right());
              const bool scope_state_changed = scope_update_state_.has_changed(scope_sample);

              if (scope_state_changed) {
                scope_manager_->submit_jobs(left_display_frame, right_display_frame);
                scope_manager_->wait_all();

                scope_update_state_.update(scope_sample);

                if (scope_manager_->has_fatal_error()) {
                  throw std::runtime_error(scope_manager_->fatal_error_message());
                }
                scope_manager_->render_all();
              }

              refresh_time_deque.push_back(-display_refresh_timer.us_until_target());
            } else {
              sleep_for_ms(refresh_time_deque.average() / 1000);
            }

            ui_refresh_performed = true;

            // Optional Shift+X diagnostics after navigation and presentation.
            // Unlike the input-handler dump, all PTS values here belong to one
            // refresh, and pending steps distinguish a batch from its result.
            if (frame_state_requested) {
              frame_state_requested = false;
              std::cout << string_sprintf("Frame state: play=%d pending=%d loop=%d right=%zu pts_left=%lld pts_right=%lld pts_ref=%lld",
                  display_->get_play(), forward_navigate_frames, display_->get_buffer_play_loop_mode() != Display::Loop::Off,
                  active_right_index_ + 1, static_cast<long long>(left_state_frame->pts), static_cast<long long>(right_state_frame->pts),
                  static_cast<long long>(ref_display_frame != nullptr ? ref_display_frame->pts : INT64_MIN)) << std::endl;
            }

            // calculate next refresh time dynamically based on target playback speed and current refresh timing
            const double target_time_us = std::max(1000.0, static_cast<double>(std::max(ffmpeg::frame_duration(left_display_frame), ffmpeg::frame_duration(right_display_frame))) / display_->get_playback_speed_factor());
            const double refresh_time_us = static_cast<double>(refresh_time_deque.average());

            next_refresh_at += std::max(1.0 + (frame_number - next_refresh_frame_number), refresh_time_us / target_time_us);
          }

          // check if sleeping is the best option for accurate playback by taking the average refresh time into account
          const int64_t time_until_final_refresh = timer_->us_until_target();

          if (!adjusting && time_until_final_refresh > 0 && time_until_final_refresh < refresh_time_deque.average()) {
            timer_->wait(time_until_final_refresh);
          } else if (time_until_final_refresh <= 0 && display_->get_buffer_play_loop_mode() != Display::Loop::Off) {
            // auto-adjust current frame during in-buffer playback
            switch (display_->get_buffer_play_loop_mode()) {
              case Display::Loop::ForwardOnly:
                frame_offset = playback_navigation::next_forward_only_offset(frame_offset, last_common_frame_index);
                break;
              case Display::Loop::PingPong: {
                const bool buffer_play_forward = display_->get_buffer_play_forward();
                const playback_navigation::PingPongStep step = playback_navigation::next_ping_pong_step(frame_offset, last_common_frame_index, buffer_play_forward);
                if (step.forward != buffer_play_forward) {
                  display_->toggle_buffer_play_direction();
                }
                frame_offset = step.offset;
                break;
              }
              default:
                break;
            }

            // update timer for accurate in-buffer playback
            const int64_t in_buffer_frame_delay = playback_timing::compute_frame_delay(ffmpeg::frame_duration(left.frames_[frame_offset].get()), ffmpeg::frame_duration(right_ptr->frames_[frame_offset].get()));

            timer_->shift_target(in_buffer_frame_delay / display_->get_playback_speed_factor());
          }

          // enter in-buffer playback once if buffer is full or EOF reached
          if (auto_loop_mode_ != Display::Loop::Off && !auto_loop_triggered && (buffer_is_full || end_of_file)) {
            display_->set_buffer_play_loop_mode(auto_loop_mode_);

            auto_loop_triggered = true;
          }
        }
      }

      if (ui_refresh_performed) {
        full_cycle_time_deque.push_back(-full_cycle_timer.us_until_target());

        // update video/UI frame rate string every second (or if deque gets full)
        if ((full_cycle_time_deque.sum() > NOMINAL_FPS_UPDATE_RATE_US) || full_cycle_time_deque.full()) {
          auto calculate_fps = [](const uint32_t num, const uint32_t denom) { return static_cast<float>(num) / static_cast<float>(denom); };

          const float video_fps = calculate_fps(ONE_SECOND_US * unique_frame_combo_tags_processed, full_cycle_time_deque.sum());
          const float ui_fps = calculate_fps(ONE_SECOND_US, full_cycle_time_deque.average());

          fps_message = string_sprintf("Video/UI FPS: %.1f/%.1f", video_fps, ui_fps);

          full_cycle_time_deque.clear();
          unique_frame_combo_tags_processed = 0;
        }
      }
    }
  } catch (...) {
    exception_holder_.store_current_exception();
  }

  // Quit queues for all videos (left and all right videos)
  quit_all_queues();
}
