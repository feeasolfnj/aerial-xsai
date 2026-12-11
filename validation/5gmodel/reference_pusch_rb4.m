% SPDX-License-Identifier: Apache-2.0
function reference_pusch_rb4(model_dir, assets, capture, output)
    % Replay the fixed 4-RB/MCS2 profile using NVIDIA 5GModel receiver functions.
    pxsch = fullfile(model_dir, 'pxsch');
    shared = fullfile(model_dir, 'shared');
    addpath(pxsch, '-begin');
    addpath(shared, '-begin');
    functions = {'gen_dmrs_sym', 'apply_ChEst_main', 'derive_equalizer', 'apply_equalizer', ...
                 'cuPhySimplifiedSoftDemapper', 'descramble_bits', 'derate_match', ...
                 'LDPC_decode', 'block_desegment', 'CRC_decode'};
    for index = 1:numel(functions)
        directory = pxsch;
        if strcmp(functions{index}, 'CRC_decode'); directory = shared; end
        assert(strcmp(which(functions{index}), fullfile(directory, [functions{index} '.m'])));
    end

    global SimCtrl;
    SimCtrl.alg.ChEst_use_vPRBs = false;
    SimCtrl.alg.pusch_equalizer_bias_corr_limit = 1e4;
    SimCtrl.alg.LDPC_enableEarlyTerm = true;
    SimCtrl.alg.LDPC_earlyTermAlg = 'PCE';
    SimCtrl.alg.LDPC_earlyTerm_NBF_num_consecutive_itr = 0;
    SimCtrl.alg.LDPC_earlyTerm_SAFEET_badItrThres = 0;

    rb = 4;
    tones = rb * 12;
    symbols = 14;
    antennas = 2;
    dmrs_symbol = 3;
    data_symbols = 4:14;
    slot = read_binary(capture, 'slot', 1, 'uint32');
    assert(slot < 20);
    input = read_binary(capture, 'iq', 2 * tones * symbols * antennas, 'uint16');
    y = reshape(complex(unpack_half(input(1:2:end)), unpack_half(input(2:2:end))), tones, symbols, antennas);

    % Decode the common Aerial coefficient files into the MATLAB table layout.
    filters = reshape(read_binary(assets, 'wfreq', 25 * 24 * 3, 'single'), 25, 24, 3);
    table.W4_middle = filters(:, :, 1);
    table.W4_lower = filters(:, :, 2);
    table.W4_upper = filters(:, :, 3);
    table.W1 = []; table.W2 = []; table.W3 = []; table.W53 = [];
    table.shiftSeq4 = read_iq(assets, 'shift', 24);
    table.unShiftSeq4 = read_iq(assets, 'unshift', 49);
    dmrs = gen_dmrs_sym(slot, tones, symbols, 41);
    pilots = dmrs(:, dmrs_symbol, 1);
    ls = reshape(y(1:2:end, dmrs_symbol, :), [], antennas) .* conj(pilots);
    h = apply_ChEst_main(y, table, slot, tones, symbols, 41, 1, 1, 0, dmrs_symbol, 1, ...
                        rb, 1, 30000, 1, 2, 0, 20, symbols, 0, 0);

    % Use the fixed profile's boosted DMRS and diagonal residual covariance.
    dmrs_grid = zeros(tones, 1);
    dmrs_grid(1:2:end) = complex(sign(real(pilots)), sign(imag(pilots)));
    h_by_rx = reshape(h, antennas, tones).';
    residual = reshape(y(:, dmrs_symbol, :), tones, antennas) - h_by_rx .* dmrs_grid;
    noise = mean(abs(residual).^2, 1);
    inv_noise = 1 ./ max(noise, 0.00025);
    % Whitening each receive antenna lets the official scalar-noise MMSE
    % equalizer use the chosen diagonal covariance with unit input noise.
    whitening = sqrt(inv_noise);
    [weights, ree] = derive_equalizer(h .* reshape(whitening, antennas, 1, 1), 1, 1, tones, 1, 0);
    symbols_eq = apply_equalizer(y .* reshape(whitening, 1, 1, antennas), weights, data_symbols, 1, tones);
    qam = 2;
    soft = zeros(qam, tones, numel(data_symbols));
    for tone = 1:tones
        lane = cuPhySimplifiedSoftDemapper(symbols_eq(tone, :).', [], qam, ree(tone));
        soft(:, tone, :) = reshape(lane, qam, 1, []);
    end
    [~, llr] = descramble_bits(soft(:), 0, 1234);

    z = 26;
    bg = 2;
    graph = load(fullfile(pxsch, 'Tanner_BG2.mat'));
    decoder_table = load(fullfile(pxsch, 'crcTable.mat'));
    names = [{'NeighborIndicies', 'numNeighbors'}, ...
             arrayfun(@(i) sprintf('NeighborPermutations_LS%d', i), 1:8, 'UniformOutput', false)];
    for index = 1:numel(names)
        name = names{index};
        decoder_table.(['BG2_' name]) = graph.(name);
    end
    systematic = 10 * z;
    with_crc = 208;
    [restored, parity_count] = derate_match(llr, bg, 1, qam, systematic, systematic - with_crc, ...
                                           with_crc, z, 1, tones * numel(data_symbols), 0, 0, numel(llr));
    [hard, iterations] = LDPC_decode(restored, parity_count, decoder_table, z, 1, bg, 7, with_crc, '16', 12);
    [tb, cb_status] = block_desegment(hard, 1, with_crc, decoder_table);
    [payload, crc_status] = CRC_decode(tb, '16', decoder_table);
    assert(numel(payload) == 192 && cb_status == 0);
    bytes = uint8((2 .^ (7:-1:0)) * double(reshape(payload, 8, [])));

    assert(isfolder(output));
    write_iq(output, 'dmrs', dmrs_grid(1:2:end));
    write_iq(output, 'ls', ls);
    write_iq(output, 'channel', h_by_rx);
    write_binary(output, 'noise', [noise, inv_noise], 'single');
    write_binary(output, 'demapper', soft, 'single');
    write_binary(output, 'llr', llr, 'single');
    write_binary(output, 'result', [uint8(crc_status), bytes], 'uint8');
    fprintf('5GMODEL_PUSCH engine=%s slot=%d crc_status=%d tb_bytes=%d ldpc_iterations=%d parity_rows=%d\n', ...
            version(), slot, crc_status, numel(bytes), iterations, parity_count);
end

function samples = unpack_half(words)
    exponent = mod(floor(words / 1024), 32);
    fraction = mod(words, 1024) / 1024;
    assert(all(exponent < 31), 'Capture must contain finite FP16 IQ');
    samples = (1 + fraction) .* 2 .^ (exponent - 15);
    subnormal = exponent == 0;
    samples(subnormal) = fraction(subnormal) * 2^-14;
    samples(words >= 32768) = -samples(words >= 32768);
end

function values = read_binary(directory, name, count, format)
    path = fullfile(directory, [name '.bin']);
    [file, message] = fopen(path, 'rb', 'ieee-le');
    assert(file >= 0, '%s', message);
    values = fread(file, count, format);
    valid = numel(values) == count && isempty(fread(file, 1, 'uint8'));
    fclose(file);
    assert(valid, 'Invalid size for %s', path);
end

function values = read_iq(directory, name, count)
    pairs = read_binary(directory, name, 2 * count, 'single');
    values = complex(pairs(1:2:end), pairs(2:2:end));
end

function write_iq(directory, name, values)
    write_binary(directory, name, [real(values(:)).'; imag(values(:)).'], 'single');
end

function write_binary(directory, name, values, format)
    path = fullfile(directory, [name '.bin']);
    [file, message] = fopen(path, 'wb', 'ieee-le');
    assert(file >= 0, '%s', message);
    count = fwrite(file, values, format);
    assert(fclose(file) == 0 && count == numel(values), 'Cannot write %s', path);
end
