% SPDX-License-Identifier: Apache-2.0
function generate_bg1_z224(model_dir, output_dir)
    % Run the unmodified NVIDIA 5GModel functions against the fixed DLSCH profile.
    pxsch = fullfile(model_dir, 'pxsch');
    shared = fullfile(model_dir, 'shared');
    addpath(pxsch, '-begin');
    addpath(shared, '-begin');
    functions = {'add_CRC_LUT', 'code_block_segment', 'LDPC_encode', 'rate_match'};
    directories = {shared, pxsch, pxsch, pxsch};
    for index = 1:numel(functions)
        assert(strcmp(which(functions{index}), fullfile(directories{index}, [functions{index} '.m'])));
    end

    z = 224;
    lifting_set = 4; % One-based 5GModel index for 7 * 2^5.
    blocks = 2;
    systematic_bits = 22 * z;
    payload_bits = 9480;
    tb_crc_bits = 24;
    block_bits = (payload_bits + tb_crc_bits) / blocks + 24;
    fillers = systematic_bits - block_bits;
    coded_bits = 14400;
    qm = 2;

    graph = load(fullfile(pxsch, 'Tanner_BG1.mat'));
    table = load(fullfile(pxsch, 'crcTable.mat'));
    names = [{'NeighborIndicies', 'numNeighbors'}, ...
             arrayfun(@(i) sprintf('NeighborPermutations_LS%d', i), 1:8, 'UniformOutput', false)];
    for index = 1:numel(names)
        name = names{index};
        table.(['BG1_' name]) = graph.(name);
    end

    seed = 20261211;
    rng(seed, 'twister');
    payload = uint8(floor(256 * rand(payload_bits / 8, 1)));
    bits = zeros(payload_bits, 1);
    for bit = 1:8
        bits(bit:8:end) = bitget(payload, 9 - bit);
    end
    tb = add_CRC_LUT(bits, '24A', table);
    cb = code_block_segment(tb, blocks, systematic_bits, fillers, block_bits, table);
    [punctured, full] = LDPC_encode(cb, blocks, systematic_bits, fillers, 1, lifting_set, z, table);
    final = rate_match(punctured, blocks, qm, 1, coded_bits / qm, 0, 1, z, 0, coded_bits);
    assert(isequal(size(full), [68 * z, blocks]) && numel(final) == coded_bits);

    assert(exist(output_dir, 'file') == 0, 'Choose a new reference directory');
    assert(mkdir(output_dir));
    write_bytes(output_dir, 'raw', [payload; zeros(tb_crc_bits / 8, 1, 'uint8')]);
    write_bytes(output_dir, 'prepared', pack_bits([bits; zeros(tb_crc_bits, 1)]));
    write_bytes(output_dir, 'tb', pack_bits(tb));
    % The XSAI packed representation stores the official -1 filler marker as zero.
    write_bytes(output_dir, 'cb', pack_bits(cb == 1));
    write_bytes(output_dir, 'code', pack_bits(full));
    write_bytes(output_dir, 'ldpc', pack_bits(full(2 * z + 1:end, :)));
    % The official rate_match result already includes bit interleaving. Undo only
    % the layout permutation to feed the existing checker's pre-interleave oracle.
    selected = permute(reshape(final, qm, coded_bits / (blocks * qm), blocks), [2, 1, 3]);
    write_bytes(output_dir, 'rate', pack_bits(selected));
    write_bytes(output_dir, 'final', pack_bits(final));
    fprintf('5GMODEL engine=%s seed=%d bg=1 zc=%d tb_bits=%d code_blocks=%d code_bits=%d output_bits=%d\n', ...
            version(), seed, z, payload_bits, blocks, numel(full), numel(final));
end

function bytes = pack_bits(bits)
    assert(all(bits(:) == 0 | bits(:) == 1));
    bytes = uint8((2 .^ (0:7)) * double(reshape(bits, 8, [])));
end

function write_bytes(directory, name, bytes)
    path = fullfile(directory, [name '.bin']);
    file = fopen(path, 'wb');
    assert(file >= 0, 'Cannot open %s', path);
    count = fwrite(file, bytes, 'uint8');
    assert(fclose(file) == 0 && count == numel(bytes), 'Cannot write %s', path);
end
