#include <string.h>
#include "isp/isp_bin.h"
#include "isp/isp_3a.h"
#include "isp/isp_iq_setting.h"

#define BIN_HEADER_SIZE 36u
#define BIN_ENTRY_SIZE 16u

static uint16_t rd16(const uint8_t *p)
{ return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t *p)
{ return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static int16_t rds16(const uint8_t *p)
{
    uint16_t value = rd16(p);
    return (int16_t)(value <= 32767u ? (int32_t)value : (int32_t)value - 65536);
}
static int32_t rds32(const uint8_t *p)
{
    uint32_t value = rd32(p);
    return value <= 0x7FFFFFFFu ? (int32_t)value :
           (int32_t)((int64_t)value - 0x100000000LL);
}
static uint32_t crc32_bytes(const uint8_t *data, size_t size)
{
    uint32_t crc = 0xFFFFFFFFu;
    size_t i;
    for (i = 0; i < size; ++i) {
        uint32_t bit;
        crc ^= data[i];
        for (bit = 0; bit < 8u; ++bit)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return crc ^ 0xFFFFFFFFu;
}

isp_status_t isp_bin_open(const void *data, size_t size, isp_bin_view_t *out)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t expected, i;
    uint16_t count;
    if (!p || !out || size < BIN_HEADER_SIZE || size > UINT32_MAX ||
        memcmp(p, "ISPB", 4) != 0 ||
        rd16(p + 4) != 1u ||
        (rd16(p + 6) != ISP_BIN_SENSOR && rd16(p + 6) != ISP_BIN_TUNING &&
         rd16(p + 6) != ISP_BIN_SENSORMODULE) ||
        rd32(p + 8) != size || rd16(p + 14) != 0u ||
        rd32(p + 16) != BIN_HEADER_SIZE ||
        crc32_bytes(p + BIN_HEADER_SIZE, size - BIN_HEADER_SIZE) != rd32(p + 20))
        return ISP_EINVAL;
    count = rd16(p + 12);
    if (count == 0u || count > ISP_BIN_MAX_SECTIONS ||
        (size_t)count * BIN_ENTRY_SIZE > size - BIN_HEADER_SIZE)
        return ISP_EINVAL;
    memset(out, 0, sizeof(*out));
    out->data = p;
    out->size = size;
    out->version = rd16(p + 4);
    out->kind = rd16(p + 6);
    out->count = count;
    out->hw_id = rd32(p + 32);
    out->sensor_id = rd32(p + 24);
    out->mode_id = rd32(p + 28);
    if (out->hw_id == 0u || out->sensor_id == 0u) return ISP_EINVAL;
    expected = BIN_HEADER_SIZE + (uint32_t)count * BIN_ENTRY_SIZE;
    for (i = 0; i < count; ++i) {
        const uint8_t *entry = p + BIN_HEADER_SIZE + i * BIN_ENTRY_SIZE;
        uint16_t type = rd16(entry);
        uint32_t offset = rd32(entry + 4);
        uint32_t length = rd32(entry + 8);
        uint32_t j;
        if (type == 0u || rd16(entry + 2) != 0u || offset != expected ||
            length == 0u || length > size - offset ||
            crc32_bytes(p + offset, length) != rd32(entry + 12))
            return ISP_EINVAL;
        for (j = 0; j < i; ++j)
            if (out->sections[j].type == type) return ISP_EINVAL;
        out->sections[i].type = type;
        out->sections[i].offset = offset;
        out->sections[i].size = length;
        expected += length;
    }
    return expected == size ? ISP_OK : ISP_EINVAL;
}

static const uint8_t *section(const isp_bin_view_t *view, uint16_t type, uint32_t *size)
{
    uint32_t i;
    *size = 0u;
    for (i = 0; i < view->count; ++i)
        if (view->sections[i].type == type) {
            *size = view->sections[i].size;
            return view->data + view->sections[i].offset;
        }
    return 0;
}

static int flag(uint8_t value) { return value <= 1u; }

static isp_status_t decode_module_identity(const uint8_t *p, uint32_t size,
                                           isp_sensormodule_t *out)
{
    isp_bin_bytes_t *names[5];
    uint32_t i, offset = 16u;
    if (!p || size < 16u || rd16(p) != 1u || !flag(p[2]) || p[3] || rd16(p + 14u))
        return ISP_EINVAL;
    names[0] = &out->module_id; names[1] = &out->sensor_name;
    names[2] = &out->actuator_id; names[3] = &out->sensor_library;
    names[4] = &out->tuning_binary;
    out->autofocus = p[2];
    for (i = 0u; i < 5u; ++i) {
        uint32_t length = rd16(p + 4u + i * 2u), j;
        if (length > size - offset || (i != 2u && !length) ||
            (i == 2u && (!!length != !!out->autofocus))) return ISP_EINVAL;
        for (j = 0u; j < length; ++j) {
            uint8_t c = p[offset + j];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
                return ISP_EINVAL;
        }
        names[i]->data = p + offset; names[i]->size = length;
        offset += length;
    }
    return offset == size ? ISP_OK : ISP_EINVAL;
}

isp_status_t isp_sensormodule_decode(const isp_bin_view_t *view,
                                    isp_sensormodule_t *out)
{
    const uint8_t *p;
    uint32_t size, i, register_size = 0u;
    const uint8_t *registers;
    isp_bin_bytes_t *docs[3];
    if (!view || !out || view->kind != ISP_BIN_SENSORMODULE || view->version != 1u)
        return ISP_EINVAL;
    memset(out, 0, sizeof(*out));
    registers = section(view, 6u, &register_size);
    p = section(view, 2u, &size);
    if (decode_module_identity(p, p ? size : 0u, out) != ISP_OK ||
        view->count != (out->autofocus ? 5u : 4u) + (registers ? 1u : 0u)) return ISP_EINVAL;
    p = section(view, 1u, &size);
    if (!p || size != 68u) return ISP_EINVAL;
    docs[0] = &out->sensor_descriptor; docs[1] = &out->module_descriptor;
    docs[2] = &out->actuator_descriptor;
    for (i = 0u; i < (out->autofocus ? 3u : 2u); ++i) {
        p = section(view, (uint16_t)(3u + i), &size);
        if (!p || size <= 4u || rd16(p) != 1u || rd16(p + 2u) != 1u)
            return ISP_EINVAL;
        docs[i]->data = p + 4u; docs[i]->size = size - 4u;
    }
    if (registers) {
        uint32_t init_count, mode_count;
        if (register_size < 12u || rd16(registers) != 1u || rd16(registers + 2u))
            return ISP_EINVAL;
        init_count = rd32(registers + 4u); mode_count = rd32(registers + 8u);
        if (!init_count || init_count > 65535u || !mode_count || mode_count > 65535u ||
            register_size != 12u + (init_count + mode_count) * 8u) return ISP_EINVAL;
        for (i = 12u; i < register_size; i += 8u)
            if (registers[i + 3u] || rd32(registers + i + 4u) > 1000000u) return ISP_EINVAL;
        out->registers.init.data = registers + 12u;
        out->registers.init.count = init_count;
        out->registers.mode.data = registers + 12u + init_count * 8u;
        out->registers.mode.count = mode_count;
    }
    return ISP_OK;
}

static isp_status_t validate_pipeline_block(uint16_t id, uint16_t revision,
                                            const uint8_t *p, uint32_t size)
{
    uint32_t i;
    switch (id) {
    case ISP_PIPELINE_INPUT_FORMATTER:
        if ((revision == 1u ? size != 8u : revision != 2u || size != 24u) ||
            !flag(p[0]) || (p[1] != 10u && p[1] != 12u) ||
            p[2] > 3u || p[3] != 0u || !rd16(p + 4u) || rd16(p + 4u) > 3840u ||
            !rd16(p + 6u) || rd16(p + 6u) > 2160u) return ISP_EINVAL;
        if (revision == 2u) {
            uint32_t width = rd16(p + 4u), height = rd16(p + 6u);
            uint32_t stride = rd32(p + 8u), minimum_stride;
            if (width < 32u || height < 32u || (width & 1u) || (height & 1u) ||
                p[12] > 1u || p[13] > 3u || p[14] > 3u || p[15] ||
                (uint32_t)rd16(p + 16u) + rd16(p + 18u) > width - 32u ||
                (uint32_t)rd16(p + 20u) + rd16(p + 22u) > height - 32u)
                return ISP_EINVAL;
            if (p[12]) {
                uint32_t group = p[1] == 10u ? 4u : 2u;
                if (width % group) return ISP_EINVAL;
                minimum_stride = width / group * (p[1] == 10u ? 5u : 3u);
            } else minimum_stride = width * 2u;
            if (stride && (stride < minimum_stride || (!p[12] && (stride & 1u))))
                return ISP_EINVAL;
        }
        return ISP_OK;
    case ISP_PIPELINE_LSC: {
        isp_pipeline_block_view_t block = {id, revision, size, p};
        return isp_iq_lsc_validate(&block);
    }
    case ISP_PIPELINE_BPC:
        if (revision >= 3u) {
            isp_pipeline_block_view_t block = {id, revision, size, p};
            isp_bpc_setting_t setting;
            return isp_iq_bpc_setting(&block, 0u, 65536u, 65536u, &setting);
        }
        if (revision == 1u)
            return size == 4u && flag(p[0]) && p[1] == 0u &&
                   rd16(p + 2u) <= 4095u ? ISP_OK : ISP_EINVAL;
        if (revision != 2u || size != 10u || !flag(p[0]) || !flag(p[1]))
            return ISP_EINVAL;
        if (rd16(p + 6u) > 4095u) return ISP_EINVAL;
        return ISP_OK;
    case ISP_PIPELINE_WB:
        if (size != 8u || !flag(p[0]) || p[1] != 0u) return ISP_EINVAL;
        for (i = 0u; i < 3u; ++i)
            if (rd16(p + 2u + i * 2u) > 4095u) return ISP_EINVAL;
        return ISP_OK;
    case ISP_PIPELINE_DG:
        if (size != 4u || !flag(p[0]) || p[1] != 0u || rd16(p + 2u) > 4095u)
            return ISP_EINVAL;
        return ISP_OK;
    case ISP_PIPELINE_DEMOSAIC:
        if ((revision == 1u ? size != 4u : revision != 2u || size != 8u) ||
            !rd16(p) || rd16(p) > 3840u ||
            !rd16(p + 2u) || rd16(p + 2u) > 2160u) return ISP_EINVAL;
        return ISP_OK;
    case ISP_PIPELINE_GAMMA: {
        isp_pipeline_block_view_t block = {id, revision, size, p};
        isp_gamma_setting_t setting;
        return isp_iq_gamma_setting(&block, NULL, &setting);
    }
    case ISP_PIPELINE_CSC:
        if (revision == 1u)
            return size == 2u && p[0] <= 1u && p[1] == 0u ? ISP_OK : ISP_EINVAL;
        if (revision != 2u || size != 24u || p[0] > 1u || !flag(p[1]) ||
            !flag(p[2]) || p[3] || rd16(p + 4u) > 4095u ||
            rds16(p + 6u) < -512 || rds16(p + 6u) > 511) return ISP_EINVAL;
        for (i = 0u; i < 4u; ++i)
            if (rds32(p + 8u + i * 4u) < -131072 ||
                rds32(p + 8u + i * 4u) > 131071) return ISP_EINVAL;
        return ISP_OK;
    case ISP_PIPELINE_GTM:
        if ((size != 7u && size != 137u) || !flag(p[0]) || !flag(p[1]) ||
            rd16(p + 2u) > 255u || !rd16(p + 4u) || p[6] > 31u)
            return ISP_EINVAL;
        if ((revision == 1u && size != (p[1] ? 137u : 7u)) ||
            (revision == 2u && size != 137u) || (revision != 1u && revision != 2u))
            return ISP_EINVAL;
        return ISP_OK;
    case ISP_PIPELINE_CNF: {
        isp_pipeline_block_view_t block = {id, revision, size, p};
        isp_cnf_setting_t setting;
        return isp_iq_cnf_setting(&block, 0u, &setting);
    }
    case ISP_PIPELINE_RESIZER:
        if (size != 7u || !flag(p[0]) || p[1] > 14u || !rd16(p + 2u) ||
            rd16(p + 2u) > 3840u || !rd16(p + 4u) || rd16(p + 4u) > 2160u ||
            !flag(p[6])) return ISP_EINVAL;
        return ISP_OK;
    case ISP_PIPELINE_OUTPUT_FORMATTER:
        if (!flag(p[0]) || p[1] != 0u) return ISP_EINVAL;
        if (revision == 1u)
            return size == 6u && rd16(p + 2u) && rd16(p + 2u) <= 3840u &&
                   rd16(p + 4u) && rd16(p + 4u) <= 2160u &&
                   !(rd16(p + 2u) & 1u) && !(rd16(p + 4u) & 1u) ?
                   ISP_OK : ISP_EINVAL;
        if (revision != 2u || size != 12u || !flag(p[2]) || p[3] != 0u ||
            !rd16(p + 4u) || rd16(p + 4u) > 3840u || !rd16(p + 6u) ||
            rd16(p + 6u) > 2160u || (rd16(p + 4u) & 1u) ||
            (rd16(p + 6u) & 1u) || rd16(p + 8u) < rd16(p + 4u) ||
            rd16(p + 10u) < rd16(p + 4u) || (rd16(p + 8u) & 1u) ||
            (rd16(p + 10u) & 1u) || (!p[2] &&
             (rd16(p + 8u) != rd16(p + 4u) || rd16(p + 10u) != rd16(p + 4u))))
            return ISP_EINVAL;
        return ISP_OK;
    case ISP_PIPELINE_BLC: {
        isp_pipeline_block_view_t view = {id, revision, size, p};
        isp_frame_iq_setting_t setting;
        return isp_iq_blc_setting(&view, 0u, &setting);
    }
    case ISP_PIPELINE_CCM: {
        uint32_t profiles, profile, k;
        uint8_t found_default = 0u;
        if (revision == 1u) {
            uint8_t seen[8] = {0};
            if (size < 4u || !flag(p[0]) || p[1] == 0u || p[1] > 8u ||
                p[2] > 7u || p[3] != 0u) return ISP_EINVAL;
            profiles = p[1];
            if (size != 4u + profiles * 30u) return ISP_EINVAL;
            for (profile = 0u; profile < profiles; ++profile) {
                const uint8_t *record = p + 4u + profile * 30u;
                if (record[0] > 7u || record[1] != 0u || seen[record[0]] ||
                    rd16(record + 2u) < 1000u || rd16(record + 2u) > 20000u)
                    return ISP_EINVAL;
                seen[record[0]] = 1u;
                if (record[0] == p[2]) found_default = 1u;
                for (k = 0u; k < 12u; ++k) {
                    int16_t value = rds16(record + 6u + k * 2u);
                    if (value < -2048 || value > 2047) return ISP_EINVAL;
                }
            }
            return found_default ? ISP_OK : ISP_EINVAL;
        }
        if (revision != 2u || size < 8u || !flag(p[0]) || p[1] > 1u ||
            !rd16(p + 4u) || rd16(p + 4u) > 32u || rd16(p + 6u) != 0u)
            return ISP_EINVAL;
        profiles = p[3];
        if (!profiles || size < 8u + profiles * 28u) return ISP_EINVAL;
        {
            uint8_t seen[32] = {0};
            uint32_t offset = 8u + profiles * 28u;
            int32_t previous_layer_max = 0;
            for (profile = 0u; profile < profiles; ++profile) {
                const uint8_t *record = p + 8u + profile * 28u;
                uint8_t id = record[0];
                if (record[1] || record[2] || record[3] ||
                    (seen[id >> 3] & (uint8_t)(1u << (id & 7u))))
                    return ISP_EINVAL;
                seen[id >> 3] |= (uint8_t)(1u << (id & 7u));
                if (id == p[2]) found_default = 1u;
                for (k = 0u; k < 12u; ++k) {
                    int16_t value = rds16(record + 4u + k * 2u);
                    if (value < -2048 || value > 2047) return ISP_EINVAL;
                }
            }
            if (!found_default) return ISP_EINVAL;
            for (profile = 0u; profile < rd16(p + 4u); ++profile) {
                int32_t minimum, maximum;
                uint8_t cct_count;
                int32_t previous_cct_max = 0;
                uint32_t leaf;
                if (offset > size || size - offset < 12u) return ISP_EINVAL;
                minimum = rds32(p + offset);
                maximum = rds32(p + offset + 4u);
                cct_count = p[offset + 8u];
                if (minimum > maximum || (p[1] == 0u && minimum < (1 << 16)) ||
                    !cct_count || cct_count > 32u ||
                    p[offset + 9u] || p[offset + 10u] || p[offset + 11u] ||
                    (profile && minimum <= previous_layer_max)) return ISP_EINVAL;
                previous_layer_max = maximum;
                offset += 12u;
                for (leaf = 0u; leaf < cct_count; ++leaf) {
                    int32_t cct_min, cct_max;
                    uint8_t id;
                    if (offset > size || size - offset < 12u) return ISP_EINVAL;
                    cct_min = rds32(p + offset);
                    cct_max = rds32(p + offset + 4u);
                    id = p[offset + 8u];
                    if (cct_min > cct_max || cct_min < (1 << 16) ||
                        cct_max > (20000 << 16) || p[offset + 9u] ||
                        p[offset + 10u] || p[offset + 11u] ||
                        (leaf && cct_min <= previous_cct_max) ||
                        !(seen[id >> 3] & (uint8_t)(1u << (id & 7u))))
                        return ISP_EINVAL;
                    previous_cct_max = cct_max;
                    offset += 12u;
                }
            }
            return offset == size ? ISP_OK : ISP_EINVAL;
        }
    }
    case ISP_PIPELINE_NOISE_2D: {
        isp_pipeline_block_view_t block = {id, revision, size, p};
        isp_noise_setting_t setting;
        return isp_iq_noise_setting(&block, 0u, &setting);
    }
    case ISP_PIPELINE_EE: {
        isp_pipeline_block_view_t block = {id, revision, size, p};
        isp_sharpness_setting_t setting;
        return isp_iq_sharpness_setting(&block, 0u, 65536u, 65536u, &setting);
    }
    default:
        return ISP_EINVAL;
    }
}

static isp_status_t decode_pipeline(const isp_bin_view_t *view,
                                   isp_pipeline_block_set_t *out,
                                   const isp_sensor_mode_t *mode)
{
    const uint8_t *data, *project;
    uint32_t size, offset = 4u, project_size;
    uint16_t schema_version, directory_revision, expected_count;
    uint16_t count, i;
    project = section(view, 0x10u, &project_size);
    if (!project || project_size < 2u) return ISP_EINVAL;
    schema_version = rd16(project);
    if (schema_version == ISP_TUNING_SCHEMA_V3) {
        directory_revision = 1u;
        expected_count = ISP_PIPELINE_BLOCK_V3_COUNT;
    } else if (ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(schema_version)) {
        directory_revision = 2u;
        expected_count = ISP_PIPELINE_BLOCK_MAX;
    } else return ISP_EINVAL;
    data = section(view, 0x204u, &size);
    if (!data || size < 4u || rd16(data) != directory_revision ||
        rd16(data + 2u) != expected_count) return ISP_EINVAL;
    count = rd16(data + 2u);
    memset(out, 0, sizeof(*out));
    for (i = 0u; i < count; ++i) {
        uint16_t id, revision;
        uint32_t length;
        if (offset > size || size - offset < 8u) return ISP_EINVAL;
        id = rd16(data + offset);
        revision = rd16(data + offset + 2u);
        length = rd32(data + offset + 4u);
        offset += 8u;
        if (id != (uint16_t)(i + 1u) || length == 0u ||
            length > size - offset ||
            (schema_version == ISP_TUNING_SCHEMA_V3 && revision != 1u) ||
            (ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(schema_version) &&
             revision != ((id == ISP_PIPELINE_BPC ||
                           id == ISP_PIPELINE_OUTPUT_FORMATTER ||
                           id == ISP_PIPELINE_CCM || id == ISP_PIPELINE_BLC ||
                           id == ISP_PIPELINE_GAMMA || id == ISP_PIPELINE_CSC ||
                           id == ISP_PIPELINE_GTM || id == ISP_PIPELINE_LSC ||
                           id == ISP_PIPELINE_INPUT_FORMATTER || id == ISP_PIPELINE_DEMOSAIC ||
                           id == ISP_PIPELINE_CNF || id == ISP_PIPELINE_NOISE_2D || id == ISP_PIPELINE_EE) ? 2u : 1u) &&
             !((id == ISP_PIPELINE_CCM || id == ISP_PIPELINE_BLC ||
                id == ISP_PIPELINE_GAMMA || id == ISP_PIPELINE_CSC ||
                id == ISP_PIPELINE_GTM || id == ISP_PIPELINE_LSC ||
                id == ISP_PIPELINE_INPUT_FORMATTER || id == ISP_PIPELINE_DEMOSAIC ||
                id == ISP_PIPELINE_CNF || id == ISP_PIPELINE_NOISE_2D || id == ISP_PIPELINE_EE) && revision == 1u) &&
             !((id == ISP_PIPELINE_BLC || id == ISP_PIPELINE_CNF || id == ISP_PIPELINE_NOISE_2D) && revision == 3u) &&
             !(id == ISP_PIPELINE_BPC && (revision == 3u || revision == 4u))) ||
            validate_pipeline_block(id, revision, data + offset, length) != ISP_OK)
            return ISP_EINVAL;
        if (id == ISP_PIPELINE_BPC && revision >= 3u) {
            isp_pipeline_block_view_t block = {id, revision, length, data + offset};
            isp_bpc_setting_t setting;
            if (isp_iq_bpc_setting(&block, 0u, mode->width, mode->height, &setting) != ISP_OK)
                return ISP_EINVAL;
        }
        if (id == ISP_PIPELINE_LSC &&
            (data[offset + 1u] > mode->width || data[offset + 2u] > mode->height))
            return ISP_EINVAL;
        if ((id == ISP_PIPELINE_INPUT_FORMATTER &&
             (data[offset + 1u] != mode->raw_bits ||
              data[offset + 2u] != mode->bayer_pattern ||
              rd16(data + offset + 4u) != mode->width ||
              rd16(data + offset + 6u) != mode->height)) ||
            (id == ISP_PIPELINE_DEMOSAIC &&
             (rd16(data + offset) != mode->width ||
              rd16(data + offset + 2u) != mode->height)) ||
            (id == ISP_PIPELINE_RESIZER &&
             (rd16(data + offset + 2u) != mode->width ||
              rd16(data + offset + 4u) != mode->height)))
            return ISP_EINVAL;
        if (id == ISP_PIPELINE_EE) {
            isp_pipeline_block_view_t block = {id, revision, length, data + offset};
            isp_sharpness_setting_t setting;
            if (isp_iq_sharpness_setting(&block, 0u, mode->width, mode->height, &setting) != ISP_OK)
                return ISP_EINVAL;
        }
        out->blocks[i].block_id = id;
        out->blocks[i].schema_revision = revision;
        out->blocks[i].size = length;
        out->blocks[i].payload = data + offset;
        offset += length;
    }
    if (offset != size) return ISP_EINVAL;
    {
        static const uint16_t sizes[15][2] = {
            {0u, 0u}, {3840u, 2160u}, {2560u, 1440u}, {2880u, 1620u},
            {2304u, 1296u}, {1920u, 1080u}, {1280u, 720u}, {960u, 540u},
            {640u, 360u}, {2592u, 1944u}, {2048u, 1536u}, {1600u, 1200u},
            {1280u, 960u}, {800u, 600u}, {640u, 480u}
        };
        const uint8_t *resize = out->blocks[ISP_PIPELINE_RESIZER - 1u].payload;
        const uint8_t *output = out->blocks[ISP_PIPELINE_OUTPUT_FORMATTER - 1u].payload;
        uint16_t input_width = rd16(resize + 2u), input_height = rd16(resize + 4u);
        uint16_t target_width = resize[1] ? sizes[resize[1]][0] : input_width;
        uint16_t target_height = resize[1] ? sizes[resize[1]][1] : input_height;
        uint16_t output_width = rd16(output + (ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(schema_version) ? 4u : 2u));
        uint16_t output_height = rd16(output + (ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(schema_version) ? 6u : 4u));
        if ((!resize[0] && resize[1] != 0u) || target_width > input_width ||
            target_height > input_height || !output[0] ||
            output_width != target_width || output_height != target_height)
            return ISP_EINVAL;
    }
    out->count = count;
    return ISP_OK;
}

const isp_pipeline_block_view_t *isp_pipeline_block_find(
    const isp_pipeline_block_set_t *set, isp_pipeline_block_id_t block_id)
{
    uint16_t i;
    if (!set || block_id < ISP_PIPELINE_INPUT_FORMATTER ||
        block_id > ISP_PIPELINE_EE || set->count > ISP_PIPELINE_BLOCK_MAX)
        return 0;
    for (i = 0u; i < set->count; ++i)
        if (set->blocks[i].block_id == (uint16_t)block_id)
            return &set->blocks[i];
    return 0;
}

#define AEC_EXT_HEADER_SIZE 52u
#define AEC_EXT_WEIGHT_TABLE_BYTES (ISP_AEC_METERING_GRID_CELLS * 2u)
#define AEC_EXT_KNEE_BYTES 20u
#define AEC_EXT_LUX_TARGET_BYTES 12u
#define AEC_EXT_BRIGHT_DARK_BYTES 32u
#define AEC_EXT_HIST_HEADER_BYTES 8u
#define AEC_EXT_HIST_REGION_BYTES 32u

static isp_status_t decode_aec_extended(const uint8_t *data, uint32_t size,
                                        isp_aec_extended_tuning_t *out)
{
    uint16_t knee_count, lux_count, region_count;
    uint32_t expected, offset, i, table;
    uint64_t expected_tolerance;
    uint16_t *weight_tables[3];
    uint64_t weight_sums[3] = {0u, 0u, 0u};
    int32_t previous_index = 0, previous_lux_end = 0;
    uint8_t have_index = 0u, have_lux = 0u;
    if (!data || !out || size < AEC_EXT_HEADER_SIZE ||
        (rd16(data) < 1u || rd16(data) > 6u) ||
        rd16(data + 2u) != 0u || data[4] > 2u ||
        !flag(data[5]) || data[6] == 0u || (data[6] & ~3u) ||
        (data[7] != 0u && data[7] != 50u && data[7] != 60u) ||
        (data[7] == 50u && !(data[6] & 1u)) ||
        (data[7] == 60u && !(data[6] & 2u)) ||
        data[8] > ISP_AEC_ANTIBANDING_MAXIMIZE_EXPOSURE ||
        !flag(data[9]) || !flag(data[10]) || !flag(data[11]))
        return ISP_EINVAL;
    knee_count = rd16(data + 12u);
    lux_count = rd16(data + 14u);
    region_count = rd16(data + 16u);
    if (rd16(data + 18u) != 0u ||
        !knee_count || knee_count > ISP_AEC_MAX_EXPOSURE_KNEES ||
        !lux_count || lux_count > ISP_AEC_MAX_LUX_TARGET_REGIONS ||
        !region_count || region_count > ISP_AEC_MAX_BRIGHT_DARK_REGIONS)
        return ISP_EINVAL;
    expected = AEC_EXT_HEADER_SIZE + 3u * AEC_EXT_WEIGHT_TABLE_BYTES +
        (uint32_t)knee_count * AEC_EXT_KNEE_BYTES +
        (uint32_t)lux_count * AEC_EXT_LUX_TARGET_BYTES +
        (uint32_t)region_count * AEC_EXT_BRIGHT_DARK_BYTES;
    if (rd16(data) >= 2u) expected += 4u;
    if (rd16(data) >= 4u) {
        uint32_t histogram_count;
        if (size < expected + AEC_EXT_HIST_HEADER_BYTES) return ISP_EINVAL;
        histogram_count = rd16(data + expected + 2u);
        if (!flag(rd16(data + expected)) || !histogram_count ||
            histogram_count > ISP_AEC_MAX_LUX_TARGET_REGIONS ||
            rd32(data + expected + 4u) >= 65536u) return ISP_EINVAL;
        expected += AEC_EXT_HIST_HEADER_BYTES + histogram_count * AEC_EXT_HIST_REGION_BYTES;
    }
    if (rd16(data) >= 5u) expected += 8u;
    if (size != expected) return ISP_EINVAL;

    memset(out, 0, sizeof(*out));
    out->revision = rd16(data);
    out->metering_mode = data[4];
    out->anti_banding_enabled = data[5];
    out->supported_flicker_mask = data[6];
    out->active_flicker_hz = data[7];
    out->anti_banding_fps_method = data[8];
    out->prefer_anti_banding_over_iso = data[9];
    out->bright_regions_enabled = data[10];
    out->dark_regions_enabled = data[11];
    out->exposure_knee_count = knee_count;
    out->lux_target_region_count = lux_count;
    out->bright_dark_region_count = region_count;
    out->lux_index_filter_factor_q16_16 = rd32(data + 20u);
    out->convergence_tolerance_q16_16 = rds32(data + 24u);
    out->convergence_unit_step_size_q16_16 = rd32(data + 28u);
    out->convergence_tolerance_multiplier_q16_16 = rd32(data + 32u);
    out->convergence_aggressiveness_q16_16 = rd32(data + 36u);
    out->minimum_exposure_period_fraction_q16_16 = rd32(data + 40u);
    out->minimum_table_weight_for_bright_q0_15 = rd16(data + 44u);
    out->maximum_stats_fraction_for_bright_q0_15 = rd16(data + 46u);
    out->minimum_table_weight_for_dark_q0_15 = rd16(data + 48u);
    out->maximum_stats_fraction_for_dark_q0_15 = rd16(data + 50u);
    expected_tolerance = ((uint64_t)out->convergence_unit_step_size_q16_16 *
        out->convergence_tolerance_multiplier_q16_16 + 32768u) >> 16;
    if (out->lux_index_filter_factor_q16_16 > 65536u ||
        out->convergence_tolerance_q16_16 < 0 ||
        !out->convergence_unit_step_size_q16_16 ||
        !out->convergence_tolerance_multiplier_q16_16 ||
        (uint32_t)out->convergence_tolerance_q16_16 != expected_tolerance ||
        out->convergence_aggressiveness_q16_16 > 65536u ||
        out->minimum_exposure_period_fraction_q16_16 < 32768u ||
        out->minimum_exposure_period_fraction_q16_16 > 98304u ||
        out->minimum_table_weight_for_bright_q0_15 > 32768u ||
        out->maximum_stats_fraction_for_bright_q0_15 > 32768u ||
        out->minimum_table_weight_for_dark_q0_15 > 32768u ||
        out->maximum_stats_fraction_for_dark_q0_15 > 32768u ||
        (out->anti_banding_enabled &&
         (out->active_flicker_hz == 0u ||
          (out->active_flicker_hz == 50u && !(out->supported_flicker_mask & 1u)) ||
          (out->active_flicker_hz == 60u && !(out->supported_flicker_mask & 2u)))))
        return ISP_EINVAL;

    weight_tables[0] = out->average_weights_q0_15;
    weight_tables[1] = out->center_weights_q0_15;
    weight_tables[2] = out->spot_weights_q0_15;
    offset = AEC_EXT_HEADER_SIZE;
    for (table = 0u; table < 3u; ++table) {
        for (i = 0u; i < ISP_AEC_METERING_GRID_CELLS; ++i) {
            uint16_t weight = rd16(data + offset);
            offset += 2u;
            if (weight > 32768u) return ISP_EINVAL;
            weight_tables[table][i] = weight;
            weight_sums[table] += weight;
        }
        if (weight_sums[table] == 0u) return ISP_EINVAL;
    }

    for (i = 0u; i < knee_count; ++i) {
        const uint8_t *row = data + offset;
        isp_aec_exposure_knee_t *knee = &out->exposure_knees[i];
        knee->exposure_index_q16_16 = rds32(row);
        knee->gain_q16_16 = rd32(row + 4u);
        knee->exposure_time_ns = (uint64_t)rd32(row + 8u) |
                                 ((uint64_t)rd32(row + 12u) << 32);
        knee->increment_priority = row[16];
        if (row[17] || row[18] || row[19] ||
            knee->exposure_index_q16_16 < -100 * 65536 ||
            knee->exposure_index_q16_16 > 1000 * 65536 ||
            knee->gain_q16_16 < 65536u || knee->gain_q16_16 > 512u * 65536u ||
            !knee->exposure_time_ns || knee->exposure_time_ns > 60000000000ull ||
            knee->increment_priority > ISP_AEC_GAIN_THEN_EXPOSURE_TIME ||
            (have_index && knee->exposure_index_q16_16 <= previous_index))
            return ISP_EINVAL;
        previous_index = knee->exposure_index_q16_16;
        have_index = 1u;
        offset += AEC_EXT_KNEE_BYTES;
    }

    for (i = 0u; i < lux_count; ++i) {
        const uint8_t *row = data + offset;
        isp_aec_lux_target_region_t *target = &out->lux_target_regions[i];
        target->lux_index_min_q16_16 = rds32(row);
        target->lux_index_max_q16_16 = rds32(row + 4u);
        target->luma_target = row[8];
        if (row[9] || row[10] || row[11] ||
            target->lux_index_min_q16_16 < 0 ||
            target->lux_index_min_q16_16 > target->lux_index_max_q16_16 ||
            !target->luma_target ||
            (have_lux && target->lux_index_min_q16_16 <= previous_lux_end))
            return ISP_EINVAL;
        previous_lux_end = target->lux_index_max_q16_16;
        have_lux = 1u;
        offset += AEC_EXT_LUX_TARGET_BYTES;
    }

    have_lux = 0u;
    previous_lux_end = 0;
    for (i = 0u; i < region_count; ++i) {
        const uint8_t *row = data + offset;
        isp_aec_bright_dark_region_t *region = &out->bright_dark_regions[i];
        region->lux_index_min_q16_16 = rds32(row);
        region->lux_index_max_q16_16 = rds32(row + 4u);
        region->bright_luma_min_q16_16 = rd32(row + 8u);
        region->bright_luma_max_q16_16 = rd32(row + 12u);
        region->dark_luma_min_q16_16 = rd32(row + 16u);
        region->dark_luma_max_q16_16 = rd32(row + 20u);
        region->bright_weight_scale_q16_16 = rd32(row + 24u);
        region->dark_weight_scale_q16_16 = rd32(row + 28u);
        if (region->lux_index_min_q16_16 < 0 ||
            region->lux_index_min_q16_16 > region->lux_index_max_q16_16 ||
            (have_lux && region->lux_index_min_q16_16 <= previous_lux_end) ||
            region->bright_luma_min_q16_16 > region->bright_luma_max_q16_16 ||
            region->dark_luma_min_q16_16 > region->dark_luma_max_q16_16 ||
            region->bright_luma_max_q16_16 > 255u * 65536u ||
            region->dark_luma_max_q16_16 > 255u * 65536u ||
            region->bright_weight_scale_q16_16 > 10u * 65536u ||
            region->dark_weight_scale_q16_16 > 10u * 65536u)
            return ISP_EINVAL;
        previous_lux_end = region->lux_index_max_q16_16;
        have_lux = 1u;
        offset += AEC_EXT_BRIGHT_DARK_BYTES;
    }
    if (out->revision >= 2u) {
        /* Validate and skip the retired wire slot. No screening configuration
         * is exposed to the algorithm, including when reading old binaries. */
        if (!flag(data[offset]) || data[offset + 1u] > (out->revision == 2u ? 1u : 0u) ||
            data[offset + 2u] > 100u || data[offset + 3u] > 100u) return ISP_EINVAL;
        if (out->revision >= 6u && (data[offset] || data[offset + 1u] ||
            data[offset + 2u] || data[offset + 3u] != 100u)) return ISP_EINVAL;
        offset += 4u;
    }
    if (out->revision >= 4u) {
        out->histogram_enabled = (uint8_t)rd16(data + offset);
        out->histogram_region_count = rd16(data + offset + 2u);
        out->histogram_target_filter_factor_q16_16 = rd32(data + offset + 4u);
        offset += AEC_EXT_HIST_HEADER_BYTES;
        have_lux = 0u;
        for (i = 0u; i < out->histogram_region_count; ++i) {
            const uint8_t *row = data + offset;
            isp_aec_histogram_region_t *region = &out->histogram_regions[i];
            region->lux_index_min_q16_16 = rds32(row);
            region->lux_index_max_q16_16 = rds32(row + 4u);
            region->min_target_adjust_ratio_q16_16 = rd32(row + 8u);
            region->max_target_adjust_ratio_q16_16 = rd32(row + 12u);
            region->hist_sat_low_ref_q16_16 = rd32(row + 16u);
            region->hist_sat_high_ref_q16_16 = rd32(row + 20u);
            region->pushup_start_q0_15 = rd16(row + 24u);
            region->pushup_end_q0_15 = rd16(row + 26u);
            region->pushdown_start_q0_15 = rd16(row + 28u);
            region->pushdown_end_q0_15 = rd16(row + 30u);
            if (region->lux_index_min_q16_16 < 0 ||
                region->lux_index_min_q16_16 > region->lux_index_max_q16_16 ||
                (have_lux && region->lux_index_min_q16_16 <= previous_lux_end) ||
                region->min_target_adjust_ratio_q16_16 < 6554u ||
                region->min_target_adjust_ratio_q16_16 > 65536u ||
                region->max_target_adjust_ratio_q16_16 < 65536u ||
                region->max_target_adjust_ratio_q16_16 > 3u * 65536u ||
                region->hist_sat_low_ref_q16_16 > region->hist_sat_high_ref_q16_16 ||
                region->hist_sat_high_ref_q16_16 > 255u * 65536u ||
                region->pushup_start_q0_15 >= region->pushup_end_q0_15 ||
                region->pushup_end_q0_15 > 32768u ||
                region->pushdown_start_q0_15 >= region->pushdown_end_q0_15 ||
                region->pushdown_end_q0_15 > 32768u) return ISP_EINVAL;
            previous_lux_end = region->lux_index_max_q16_16;
            have_lux = 1u;
            offset += AEC_EXT_HIST_REGION_BYTES;
        }
    }
    if (out->revision >= 5u) {
        out->start_exposure_index_q16_16 = rds32(data + offset);
        out->startup_luma_target = data[offset + 4u];
        if (knee_count < 2u || out->start_exposure_index_q16_16 < 0 ||
            out->start_exposure_index_q16_16 < out->exposure_knees[0].exposure_index_q16_16 ||
            out->start_exposure_index_q16_16 >
                out->exposure_knees[knee_count - 1u].exposure_index_q16_16 ||
            !out->startup_luma_target || data[offset + 5u] ||
            data[offset + 6u] || data[offset + 7u]) return ISP_EINVAL;
        out->startup_enabled = 1u;
        offset += 8u;
    }
    if (offset != size) return ISP_EINVAL;
    out->valid = 1u;
    return ISP_OK;
}

static isp_status_t decode_awb_distance(const uint8_t *data, uint32_t size,
                                        isp_awb_tuning_t *config)
{
    uint32_t offset = 8u, i, j, k;
    uint16_t flags;
    if (size < 8u) return ISP_EINVAL;
    flags = rd16(data);
    config->reference_point_count = rd16(data + 2u);
    config->distance_lux_count = rd16(data + 4u);
    if ((flags & ~3u) || rd16(data + 6u) ||
        config->reference_point_count > ISP_AWB_MAX_REFERENCE_POINTS ||
        !config->distance_lux_count || config->distance_lux_count > ISP_AWB_MAX_DISTANCE_LUX_REGIONS)
        return ISP_EINVAL;
    config->reference_points_enabled = (flags & 1u) != 0u;
    config->distance_enabled = (flags & 2u) != 0u;
    for (i = 0u; i < config->reference_point_count; ++i, offset += 12u) {
        isp_awb_reference_point_t *point = &config->reference_points[i];
        if (offset + 12u > size || data[offset] != i) return ISP_EINVAL;
        point->enabled = data[offset + 1u];
        point->cct_kelvin = rd16(data + offset + 2u);
        point->rg_q16_16 = rd32(data + offset + 4u);
        point->bg_q16_16 = rd32(data + offset + 8u);
    }
    for (i = 0u; i < config->distance_lux_count; ++i) {
        isp_awb_distance_lux_region_t *lux = &config->distance_lux_regions[i];
        if (offset + 12u > size) return ISP_EINVAL;
        lux->start_q16_16 = rds32(data + offset);
        lux->end_q16_16 = rds32(data + offset + 4u);
        lux->cct_count = rd16(data + offset + 8u);
        if (rd16(data + offset + 10u) || !lux->cct_count || lux->cct_count > ISP_AWB_MAX_DISTANCE_CCT_REGIONS)
            return ISP_EINVAL;
        offset += 12u;
        for (j = 0u; j < lux->cct_count; ++j) {
            isp_awb_distance_cct_region_t *cct = &lux->cct_regions[j];
            if (offset + 12u > size) return ISP_EINVAL;
            cct->start_q16_16 = rds32(data + offset);
            cct->end_q16_16 = rds32(data + offset + 4u);
            cct->band_count = rd16(data + offset + 8u);
            if (rd16(data + offset + 10u) || !cct->band_count || cct->band_count > ISP_AWB_MAX_DISTANCE_BANDS)
                return ISP_EINVAL;
            offset += 12u;
            for (k = 0u; k < cct->band_count; ++k, offset += 12u) {
                isp_awb_distance_band_t *band = &cct->bands[k];
                if (offset + 12u > size) return ISP_EINVAL;
                band->start_q16_16 = rds32(data + offset);
                band->end_q16_16 = rds32(data + offset + 4u);
                band->weight_q16_16 = rd32(data + offset + 8u);
            }
        }
    }
    return offset == size ? isp_awb_distance_validate(config) : ISP_EINVAL;
}

static isp_status_t decode_awb_illuminant(const uint8_t *data, uint32_t size,
                                        isp_awb_tuning_t *config)
{
    uint32_t offset = 4u, i, j;
    if (size < 4u || rd16(data) > 1u) return ISP_EINVAL;
    config->illuminant_weight_enabled = (uint8_t)rd16(data);
    config->illuminant_lux_count = rd16(data + 2u);
    if (!config->illuminant_lux_count ||
        config->illuminant_lux_count > ISP_AWB_MAX_ILLUMINANT_LUX_REGIONS) return ISP_EINVAL;
    for (i = 0u; i < config->illuminant_lux_count; ++i) {
        isp_awb_illuminant_lux_region_t *lux = &config->illuminant_lux_regions[i];
        if (offset + 12u > size) return ISP_EINVAL;
        lux->start_q16_16 = rds32(data + offset);
        lux->end_q16_16 = rds32(data + offset + 4u);
        lux->cct_count = rd16(data + offset + 8u);
        if (rd16(data + offset + 10u) || !lux->cct_count ||
            lux->cct_count > ISP_AWB_MAX_ILLUMINANT_CCT_REGIONS) return ISP_EINVAL;
        offset += 12u;
        for (j = 0u; j < lux->cct_count; ++j, offset += 12u) {
            isp_awb_illuminant_cct_region_t *cct = &lux->cct_regions[j];
            if (offset + 12u > size) return ISP_EINVAL;
            cct->start_q16_16 = rds32(data + offset);
            cct->end_q16_16 = rds32(data + offset + 4u);
            cct->weight_q16_16 = rd32(data + offset + 8u);
        }
    }
    return offset == size ? isp_awb_distance_validate(config) : ISP_EINVAL;
}

/* Fixed-target block payloads. Values remain normalized tuning parameters;
 * the hardware backend converts them to the final CSR and LUT programming. */
static isp_status_t decode_tuning(const isp_bin_view_t *view, isp_package_t *out)
{
    const uint8_t *project, *aec, *awb, *af, *aec_extended, *blc, *ccm, *noise, *sharp;
    uint32_t size, aec_size, awb_size, af_size, aec_extended_size, i, j, count, ccm_count;
    uint32_t previous_mode = 0u;
    uint32_t previous_profile = 0u, previous_gain = 0u, schema_version;
    uint8_t have_previous = 0u, have_default = 0u;
    if ((view->count != 5u && view->count != 6u && view->count != 7u &&
         view->count != 8u && view->count != 9u) ||
        view->version != 1u)
        return ISP_EINVAL;
    project = section(view, 0x10u, &size);
    if (!project || size != 8u ||
        (rd16(project) != ISP_TUNING_SCHEMA_V1 &&
         rd16(project) != ISP_TUNING_SCHEMA_V2 &&
         rd16(project) != ISP_TUNING_SCHEMA_V3 &&
         rd16(project) != ISP_TUNING_SCHEMA_V4 &&
         rd16(project) != ISP_TUNING_SCHEMA_V5) ||
        rd16(project + 2u) != 0u ||
        rd32(project + 4u) >
            (ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(rd16(project)) ? 255u : 7u))
        return ISP_EINVAL;
    schema_version = rd16(project);
    if ((schema_version == ISP_TUNING_SCHEMA_V3 && view->count != 9u) ||
        (schema_version == ISP_TUNING_SCHEMA_V4 &&
         view->count != (section(view, 0x11u, &size) ? 6u : 5u)) ||
        (schema_version == ISP_TUNING_SCHEMA_V5 &&
         view->count != (section(view, 0x11u, &size) ? 7u : 6u)) ||
        ((schema_version == ISP_TUNING_SCHEMA_V1 ||
          schema_version == ISP_TUNING_SCHEMA_V2) && view->count != 8u))
        return ISP_EINVAL;
    out->tuning.version = schema_version;
    {
        const uint8_t *binding = section(view, 0x11u, &size);
        isp_sensormodule_t info;
        memset(&info, 0, sizeof(info));
        if (binding && decode_module_identity(binding, size, &info) != ISP_OK)
            return ISP_EINVAL;
    }
    out->tuning.default_profile_id = rd32(project + 4u);
    aec = section(view, 0x100u, &aec_size);
    awb = section(view, 0x101u, &awb_size);
    af = section(view, 0x102u, &af_size);
    aec_extended = section(view, 0x103u, &aec_extended_size);
    if (schema_version == ISP_TUNING_SCHEMA_V1) {
        if (!aec || aec_size != 4u || rd16(aec) != 1u ||
            aec[2] == 0u || aec[3] > 100u) return ISP_EINVAL;
        out->tuning.ae_target_luma = aec[2];
        out->tuning.ae_speed_percent = aec[3];
        if (!awb || awb_size != 4u || rd16(awb) != 1u ||
            awb[2] > 100u || awb[3] != 0u) return ISP_EINVAL;
        out->tuning.awb_speed_percent = awb[2];
        out->tuning.awb.min_gain_q8 = 128u;
        out->tuning.awb.max_gain_q8 = 1024u;
        out->tuning.awb.illuminant_mask = 0x0Fu;
        if (!af || af_size != 4u || rd16(af) != 1u || af[2] != 0u ||
            af[3] != 0u) return ISP_EINVAL;
    } else {
        if (!aec || aec_size != 11u || rd16(aec) != 2u ||
            aec[2] == 0u || aec[3] > 100u ||
            aec[4] == 0u || aec[4] > 32u || aec[5] == 0u || aec[5] > 24u ||
            aec[6] != ISP_AEC_HISTOGRAM_MAX_BINS ||
            (aec[7] & ~3u) || (aec[8] & ~3u) ||
            (aec[9] != 0u && aec[9] != 50u && aec[9] != 60u) ||
            (aec[9] == 50u && !(aec[8] & 1u)) ||
            (aec[9] == 60u && !(aec[8] & 2u)) || aec[10] > 1u)
            return ISP_EINVAL;
        out->tuning.ae_target_luma = aec[2];
        out->tuning.ae_speed_percent = aec[3];
        out->tuning.aec.grid_columns = aec[4];
        out->tuning.aec.grid_rows = aec[5];
        out->tuning.aec.histogram_bins = aec[6];
        /* aec[7] is a retired rejection-flags slot, not algorithm tuning. */
        out->tuning.aec.anti_flicker_mask = aec[8];
        out->tuning.aec.anti_flicker_hz = aec[9];
        out->tuning.aec.exposure_priority = aec[10];

        if (!awb || awb_size < 12u ||
            (rd16(awb) != 2u && rd16(awb) != 4u && rd16(awb) != 5u && rd16(awb) != 6u && rd16(awb) != 7u && rd16(awb) != 8u) ||
            (rd16(awb) == 2u && awb_size != 12u) ||
            awb[2] > 100u || awb[3] == 0u || awb[3] > 32u ||
            awb[4] == 0u || awb[4] > 24u || (awb[5] & ~3u) ||
            awb[6] == 0u || (awb[6] & ~0x0Fu) || awb[7] != 0u ||
            rd16(awb + 8u) < 128u || rd16(awb + 10u) > 1024u ||
            rd16(awb + 8u) > rd16(awb + 10u)) return ISP_EINVAL;
        out->tuning.awb_speed_percent = awb[2];
        out->tuning.awb.grid_columns = awb[3];
        out->tuning.awb.grid_rows = awb[4];
        out->tuning.awb.reject_underexposed = (awb[5] & 1u) != 0u;
        out->tuning.awb.reject_saturated = (awb[5] & 2u) != 0u;
        out->tuning.awb.illuminant_mask = awb[6];
        out->tuning.awb.min_gain_q8 = rd16(awb + 8u);
        out->tuning.awb.max_gain_q8 = rd16(awb + 10u);
        if (rd16(awb) >= 4u) {
            isp_awb_tuning_t *config = &out->tuning.awb;
            uint32_t offset = 20u, r, base_size;
            if (awb_size < 20u || awb[12] > 1u || awb[15] ||
                !awb[13] || awb[13] > ISP_AWB_MAX_SCREEN_REGIONS ||
                !awb[14] || awb[14] > ISP_AWB_MAX_SCREEN_REGIONS) return ISP_EINVAL;
            base_size = 20u + 12u*(awb[13] + awb[14]) + (rd16(awb) >= 5u ? 12u : 0u);
            if (awb_size < base_size || (rd16(awb) < 6u && awb_size != base_size)) return ISP_EINVAL;
            config->screening_present = 1u;
            config->screening_enabled = awb[12];
            config->dark_region_count = awb[13];
            config->saturation_region_count = awb[14];
            config->ue_threshold_raw12 = rd16(awb + 16u);
            config->oe_threshold_raw12 = rd16(awb + 18u);
            for (r = 0u; r < config->dark_region_count; ++r, offset += 12u) {
                isp_awb_dark_region_t *region = &config->dark_regions[r];
                region->lux_start_q16_16 = rds32(awb + offset);
                region->lux_end_q16_16 = rds32(awb + offset + 4u);
                region->percent_q16_16 = rd32(awb + offset + 8u);
            }
            for (r = 0u; r < config->saturation_region_count; ++r, offset += 12u) {
                isp_awb_saturation_region_t *region = &config->saturation_regions[r];
                region->lux_start_q16_16 = rds32(awb + offset);
                region->lux_end_q16_16 = rds32(awb + offset + 4u);
                region->percent_q16_16 = rd32(awb + offset + 8u);
            }
            if (rd16(awb) >= 5u) {
                if (rd16(awb + offset) > 1u || rd16(awb + offset + 10u)) return ISP_EINVAL;
                config->startup_enabled = (uint8_t)rd16(awb + offset);
                config->startup_gain_q8[0] = rd16(awb + offset + 2u);
                config->startup_gain_q8[1] = rd16(awb + offset + 4u);
                config->startup_gain_q8[2] = rd16(awb + offset + 6u);
                config->startup_cct_kelvin = rd16(awb + offset + 8u);
                if (config->startup_gain_q8[1] != 256u ||
                    config->startup_gain_q8[0] < config->min_gain_q8 ||
                    config->startup_gain_q8[0] > config->max_gain_q8 ||
                    config->startup_gain_q8[2] < config->min_gain_q8 ||
                    config->startup_gain_q8[2] > config->max_gain_q8 ||
                    config->startup_cct_kelvin < 1000u || config->startup_cct_kelvin > 20000u)
                    return ISP_EINVAL;
                offset += 12u;
            }
            if (rd16(awb) == 6u && decode_awb_distance(awb + offset, awb_size-offset, config) != ISP_OK)
                return ISP_EINVAL;
            if (rd16(awb) >= 7u) {
                uint32_t distance_size, table_end = awb_size;
                if (rd16(awb) >= 8u) {
                    const uint8_t *temporal;
                    uint32_t expected_speed;
                    if (offset + 20u > awb_size) return ISP_EINVAL;
                    table_end -= 16u;
                    temporal = awb + table_end;
                    if (rd16(temporal) > 1u || rd16(temporal + 2u) > 100u ||
                        rd32(temporal + 4u) > 65536u || rd32(temporal + 8u) > 65536u ||
                        rd32(temporal + 12u)) return ISP_EINVAL;
                    config->temporal_convergence_present = 1u;
                    config->temporal_convergence_enabled = (uint8_t)rd16(temporal);
                    config->camera_start_frame_count = rd16(temporal + 2u);
                    config->normal_speed_q16_16 = rd32(temporal + 4u);
                    config->camera_start_speed_q16_16 = rd32(temporal + 8u);
                    expected_speed = config->temporal_convergence_enabled ?
                        (config->normal_speed_q16_16*100u + 32768u)/65536u : 100u;
                    if (awb[2] != expected_speed) return ISP_EINVAL;
                }
                if (offset + 4u > awb_size) return ISP_EINVAL;
                distance_size = rd32(awb + offset);
                offset += 4u;
                if (distance_size > table_end-offset ||
                    decode_awb_distance(awb + offset, distance_size, config) != ISP_OK) return ISP_EINVAL;
                offset += distance_size;
                if (decode_awb_illuminant(awb + offset, table_end-offset, config) != ISP_OK) return ISP_EINVAL;
            }
            if (isp_awb_screening_validate(config) != ISP_OK) return ISP_EINVAL;
        }
        if (!af || af_size != 4u || rd16(af) != 2u || af[2] != 0u || af[3] != 0u)
            return ISP_EINVAL;
    }
    if (schema_version == ISP_TUNING_SCHEMA_V5 &&
        (!aec_extended || decode_aec_extended(aec_extended, aec_extended_size,
                                                &out->tuning.aec_extended) != ISP_OK))
        return ISP_EINVAL;
    if (schema_version == ISP_TUNING_SCHEMA_V5) {
        const isp_aec_extended_tuning_t *ext = &out->tuning.aec_extended;
        if (out->tuning.ae_target_luma != ext->lux_target_regions[0].luma_target ||
            (ext->revision >= 6u && aec[7] != 0u) ||
            (ext->anti_banding_enabled &&
             (out->tuning.aec.anti_flicker_mask != ext->supported_flicker_mask ||
              out->tuning.aec.anti_flicker_hz != ext->active_flicker_hz)) ||
            (!ext->anti_banding_enabled &&
             (out->tuning.aec.anti_flicker_mask != 0u ||
              out->tuning.aec.anti_flicker_hz != 0u)))
            return ISP_EINVAL;
    }
    if (ISP_TUNING_SCHEMA_HAS_TYPED_PIPELINE(schema_version))
        return decode_pipeline(view, &out->pipeline, &out->sensor_mode);
    blc = section(view, 0x200u, &size);
    if (!blc || size < 4u || rd16(blc) != 1u) return ISP_EINVAL;
    count = rd16(blc + 2u);
    if (count == 0u || count > ISP_MAX_IQ_PROFILES ||
        size != 4u + count * 20u) return ISP_EINVAL;
    noise = section(view, 0x202u, &size);
    if (!noise || size != 4u + count * 14u || rd16(noise) != 1u ||
        rd16(noise + 2u) != count) return ISP_EINVAL;
    sharp = section(view, 0x203u, &size);
    if (!sharp || size != 4u + count * 14u || rd16(sharp) != 1u ||
        rd16(sharp + 2u) != count) return ISP_EINVAL;
    ccm = section(view, 0x201u, &size);
    if (!ccm || size < 4u || rd16(ccm) != 1u) return ISP_EINVAL;
    ccm_count = rd16(ccm + 2u);
    if (!ccm_count || ccm_count > ISP_MAX_IQ_PROFILES ||
        size != 4u + ccm_count * 40u) return ISP_EINVAL;
    out->iq.count = count;
    for (i = 0u; i < count; ++i) {
        const uint8_t *b = blc + 4u + i * 20u;
        const uint8_t *n = noise + 4u + i * 14u;
        const uint8_t *s = sharp + 4u + i * 14u;
        isp_iq_profile_t *profile = &out->iq.profiles[i];
        uint32_t mode = rd32(b), profile_id = rd32(b + 4u), gain = rd32(b + 8u);
        uint8_t found_ccm = 0u;
        if (mode > ISP_MODE_IR || profile_id > 7u || gain < 256u ||
            (have_previous && (mode < previous_mode ||
             (mode == previous_mode && profile_id < previous_profile) ||
             (mode == previous_mode && profile_id == previous_profile &&
              gain <= previous_gain))) ||
            rd32(n) != mode || rd32(n + 4u) != profile_id ||
            rd32(n + 8u) != gain ||
            rd32(s) != mode || rd32(s + 4u) != profile_id ||
            rd32(s + 8u) != gain)
            return ISP_EINVAL;
        previous_mode = mode; previous_profile = profile_id;
        previous_gain = gain; have_previous = 1u;
        profile->mode = (isp_mode_t)mode;
        profile->profile_id = profile_id;
        profile->gain_q8 = gain;
        for (j = 0u; j < 4u; ++j)
            profile->cfg.black_level[j] = rd16(b + 12u + j * 2u);
        profile->cfg.denoise = rd16(n + 12u);
        profile->cfg.sharpen = rd16(s + 12u);
        if (profile->cfg.denoise > 1023u || profile->cfg.sharpen > 1023u)
            return ISP_EINVAL;
        for (j = 0u; j < ccm_count; ++j) {
            const uint8_t *c = ccm + 4u + j * 40u;
            uint32_t k;
            if (rd32(c) != mode || rd32(c + 4u) != profile_id) continue;
            if (found_ccm || rd32(c + 8u) < 1000u ||
                rd32(c + 8u) > 20000u || rd32(c + 12u) > 65535u)
                return ISP_EINVAL;
            for (k = 0u; k < 9u; ++k)
                profile->cfg.ccm_q10[k] = rds16(c + 16u + k * 2u);
            for (k = 0u; k < 3u; ++k)
                if (rds16(c + 34u + k * 2u) != 0) return ISP_EINVAL;
            found_ccm = 1u;
        }
        if (!found_ccm) return ISP_EINVAL;
        if (mode == ISP_MODE_LINEAR &&
            profile_id == out->tuning.default_profile_id) {
            if (!have_default) out->tuning.static_cfg = profile->cfg;
            have_default = 1u;
        }
    }
    if (!have_default) return ISP_EINVAL;
    for (j = 0u; j < ccm_count; ++j) {
        const uint8_t *c = ccm + 4u + j * 40u;
        uint8_t found_profile = 0u;
        for (i = 0u; i < count; ++i)
            if ((uint32_t)out->iq.profiles[i].mode == rd32(c) &&
                out->iq.profiles[i].profile_id == rd32(c + 4u))
                found_profile = 1u;
        if (!found_profile) return ISP_EINVAL;
    }
    if (ISP_TUNING_SCHEMA_HAS_PIPELINE(schema_version))
        return decode_pipeline(view, &out->pipeline, &out->sensor_mode);
    return ISP_OK;
}

isp_status_t isp_package_decode(const isp_bin_view_t *sensor,
                                const isp_bin_view_t *tuning,
                                isp_package_t *out)
{
    const uint8_t *mode;
    uint32_t length;
    isp_sensor_mode_t *m;
    if (!sensor || !tuning || !out ||
        (sensor->kind != ISP_BIN_SENSOR && sensor->kind != ISP_BIN_SENSORMODULE) ||
        tuning->kind != ISP_BIN_TUNING ||
        (sensor->kind == ISP_BIN_SENSOR && sensor->count != 1u) || sensor->version != 1u ||
        tuning->version != 1u ||
        sensor->hw_id != tuning->hw_id ||
        sensor->sensor_id != tuning->sensor_id ||
        sensor->mode_id != tuning->mode_id) return ISP_EINVAL;
    mode = section(sensor, 1u, &length);
    if (!mode || length != 68u) return ISP_EINVAL;
    memset(out, 0, sizeof(*out));
    if (sensor->kind == ISP_BIN_SENSORMODULE) {
        const uint8_t *binding, *module;
        uint32_t binding_size, module_size;
        if (isp_sensormodule_decode(sensor, &out->module) != ISP_OK) return ISP_EINVAL;
        module = section(sensor, 2u, &module_size);
        binding = section(tuning, 0x11u, &binding_size);
        if (!module || !binding || binding_size != module_size ||
            memcmp(binding, module, module_size) != 0) return ISP_EINVAL;
    }
    out->hw_id = sensor->hw_id;
    out->sensor_id = sensor->sensor_id;
    out->mode_id = sensor->mode_id;
    m = &out->sensor_mode;
    m->width = rd32(mode); m->height = rd32(mode + 4);
    m->fps_num = rd32(mode + 8); m->fps_den = rd32(mode + 12);
    m->line_length_pck = rd32(mode + 16);
    m->frame_length_lines = rd32(mode + 20);
    m->pixel_clock_hz = rd32(mode + 24);
    m->csi_lanes = rd32(mode + 28);
    m->csi_lane_rate_mbps = rd32(mode + 32);
    m->csi_virtual_channels = rd32(mode + 36);
    m->raw_bits = rd32(mode + 40);
    m->limits.min_exposure_lines = rd32(mode + 44);
    m->limits.max_exposure_lines = rd32(mode + 48);
    m->limits.min_analog_gain_q8 = rd32(mode + 52);
    m->limits.max_analog_gain_q8 = rd32(mode + 56);
    m->control_latency_frames = rd32(mode + 60);
    m->bayer_pattern = rd32(mode + 64);
    if (!m->width || !m->height || m->line_length_pck < m->width ||
        m->frame_length_lines < m->height || !m->fps_den ||
        !m->fps_num || !m->pixel_clock_hz ||
        (m->csi_lanes != 1u && m->csi_lanes != 2u && m->csi_lanes != 4u) ||
        !m->csi_lane_rate_mbps || m->csi_lane_rate_mbps > 1792u ||
        m->csi_virtual_channels < 1u || m->csi_virtual_channels > 2u ||
        (m->raw_bits != 10u && m->raw_bits != 12u) ||
        m->bayer_pattern > 3u ||
        !m->limits.min_exposure_lines ||
        m->limits.min_exposure_lines > m->limits.max_exposure_lines ||
        m->limits.max_exposure_lines >= m->frame_length_lines ||
        !m->limits.min_analog_gain_q8 ||
        m->limits.min_analog_gain_q8 > m->limits.max_analog_gain_q8 ||
        !m->control_latency_frames || m->control_latency_frames > 8u)
        return ISP_EINVAL;
    {
        uint64_t expected = (uint64_t)m->line_length_pck *
                            m->frame_length_lines * m->fps_num;
        uint64_t actual = (uint64_t)m->pixel_clock_hz * m->fps_den;
        uint64_t difference = expected > actual ? expected - actual : actual - expected;
        if (difference * 100u > expected * 2u) return ISP_EINVAL;
    }
    return decode_tuning(tuning, out);
}
