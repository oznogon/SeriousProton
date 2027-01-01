#include "graphics/ktx2texture.h"

#include <limits>
#include <mutex>

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-value"
#pragma GCC diagnostic ignored "-Wclass-memaccess"
#endif//__GNUC__
#include <transcoder/basisu_transcoder.h>
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif//__GNUC__

namespace sp {
    class KTX2Texture::Details final
    {
    public:
        static std::unique_ptr<Details> load(std::vector<uint8_t>&& data)
        {
            static std::once_flag transcoder_init;
            std::call_once(transcoder_init, [] { basist::basisu_transcoder_init(true); });

            if (data.size() > std::numeric_limits<uint32_t>::max())
                return {};

            std::unique_ptr<Details> result{ new Details{} };
            result->transcoding_data = std::move(data);

            if (!result->transcoder.init(
                    result->transcoding_data.data(), static_cast<uint32_t>(result->transcoding_data.size())))
                return {};
            if (!result->transcoder.start_transcoding())
                return {};
            return result;
        }

        template<typename T>
        std::vector<T> transcode(uint32_t mip_level, basist::transcoder_texture_format target_format)
        {
            basist::ktx2_image_level_info info;
            if (!transcoder.get_image_level_info(info, mip_level, 0, 0))
                return {};

            const auto is_uncompressed = basist::basis_transcoder_format_is_uncompressed(target_format);
            uint32_t total_blocks_or_pixels = info.m_total_blocks;
            if (is_uncompressed)
            {
                const auto pixel_count = static_cast<uint64_t>(info.m_orig_width) * info.m_orig_height;
                if (pixel_count > std::numeric_limits<uint32_t>::max())
                    return {};
                total_blocks_or_pixels = static_cast<uint32_t>(pixel_count);
            }

            const auto total_bytes = basist::basis_compute_transcoded_image_size_in_bytes(
                target_format, info.m_orig_width, info.m_orig_height);
            if (total_bytes == 0 || total_bytes % sizeof(T) != 0)
                return {};

            std::vector<T> pixels_or_blocks(total_bytes / sizeof(T));

            if (!transcoder.transcode_image_level(
                    info.m_level_index, 0, 0, pixels_or_blocks.data(), total_blocks_or_pixels, target_format))
                return {};

            return pixels_or_blocks;
        }

        ~Details()
        {
            transcoder.clear();
        }

        glm::ivec2 getSize(uint32_t mip_level) const
        {
            basist::ktx2_image_level_info info;
            if (!transcoder.get_image_level_info(info, mip_level, 0, 0))
                return {};

            return glm::ivec2{ info.m_orig_width, info.m_orig_height };
        }

        uint32_t getMipCount() const
        {
            return transcoder.get_levels();
        }
    private:
        basist::ktx2_transcoder transcoder;
        std::vector<uint8_t> transcoding_data;
    };

    bool KTX2Texture::loadFromStream(P<ResourceStream> stream)
    {
        if (!stream)
            return false;

        std::vector<uint8_t> data(stream->getSize());
        stream->read(data.data(), data.size());
        details = Details::load(std::move(data));

        return details != nullptr;
    }

    std::optional<Image> KTX2Texture::toImage(uint32_t mip_level)
    {
        if (!details)
            return {};

        auto pixels = details->transcode<glm::u8vec4>(mip_level, basist::transcoder_texture_format::cTFRGBA32);
        if (pixels.empty())
            return {};

        return std::make_optional<Image>(getSize(mip_level), std::move(pixels));
    }

    glm::ivec2 KTX2Texture::getSize(uint32_t mip_level) const
    {
        return details ? details->getSize(mip_level) : glm::ivec2{};
    }

    uint32_t KTX2Texture::getMipCount() const
    {
        if (!details)
            return 0;
        return details->getMipCount();
    }

    KTX2Texture::KTX2Texture() = default;
    KTX2Texture::~KTX2Texture() = default;
    KTX2Texture::KTX2Texture(KTX2Texture&&) = default;
    KTX2Texture& KTX2Texture::operator =(KTX2Texture&&) = default;
} // namespace sp
