-- Build a bounded, code-constrained pool; the host scores it off the key thread.
-- Every key touching this one on a physical ANSI keyboard (home row offset a
-- quarter key, bottom row three quarters). shortcut: non-QWERTY system layouts
-- still use this table; derive it from the active keyboard layout if that matters.
local NEIGHBORS = {
    q = "wa", w = "qeas", e = "wrsd", r = "etdf", t = "ryfg",
    y = "tugh", u = "yihj", i = "uojk", o = "ipkl", p = "ol",
    a = "qwsz", s = "weadzx", d = "ersfxc", f = "rtdgcv", g = "tyfhvb",
    h = "yugjbn", j = "uihknm", k = "iojlm", l = "opk", z = "asx",
    x = "sdzc", c = "dfxv", v = "fgcb", b = "ghvn", n = "hjbm",
    m = "jkn",
}
-- At most 6 keys x 6 neighbors + 5 swaps + 6 deletions = 47 lookups per code.
local MAX_POOL = 96
local MAX_LEGAL = 5
local MAX_INSPECTED = 12
local MAX_ENHANCED_LEGAL = 12
local PREFIX_INSPECTION_LIMIT = MAX_POOL * 2
local SHORT_MISSING_SLOTS = 24
local LETTERS = "abcdefghijklmnopqrstuvwxyz"
local MISSING_SLOTS = 40
local MISSING_SECONDS = 0.004
local MISSING_MAX_TABLES = 4
local MISSING_MAX_SOURCES = 64
local MISSING_MAX_INSPECTED = 6

local function is_han_codepoint(code)
    return (code >= 0x3400 and code <= 0x9fff)
        or (code >= 0xf900 and code <= 0xfaff)
        or (code >= 0x20000 and code <= 0x3134f)
end

local function has_two_han_context(context, prefix)
    local ok, supplied = pcall(function() return context:get_property("xmjd6_before_cursor") end)
    if not ok or type(supplied) ~= "string" or string.byte(supplied, 1) ~= 1 then return false end
    local count = 0
    local text = supplied:sub(2) .. (prefix or "")
    for _, code in utf8.codes(text:sub(utf8.offset(text, -64) or 1)) do
        if is_han_codepoint(code) then
            count = count + 1
            if count >= 2 then return true end
        end
    end
    return false
end

local function supported(candidate, short)
    if candidate.type ~= "table" and candidate.type ~= "completion"
        and candidate.type ~= "user_table" then return false end
    local text = candidate.text
    local length = utf8.len(text)
    if short then
        if candidate.type == "completion" or length ~= 1 then return false end
        local c = utf8.codepoint(text)
        return (c >= 0x3400 and c <= 0x9fff) or (c >= 0xf900 and c <= 0xfaff)
            or (c >= 0x20000 and c <= 0x323af)
    end
    return length and length > 0 and length <= 16 and not text:find("[%c]")
end

local function exact_tables(env)
    if env.exact_tables then return env.exact_tables end
    -- Reuse the existing primary translator. A second native translator
    -- attached to a writable dictionary would register duplicate commit hooks.
    local tables = { env.exact_translator }
    local function add(namespace)
        if #tables >= MISSING_MAX_TABLES then return end
        local ok, translator = pcall(function()
            local component = Component.TableTranslator(env.engine, namespace, "table_translator")
            if component then component.enable_completion = false end
            return component
        end)
        if ok and translator then tables[#tables + 1] = translator end
    end
    -- Rime flattens every enabled import table into the primary dictionary.
    local config = env.engine.schema and env.engine.schema.config
    if config then
        local ok, size = pcall(function() return config:get_list_size("engine/translators") end)
        local seen = { translator = true }
        for i = 0, math.min(ok and size or 0, MISSING_MAX_SOURCES) - 1 do
            local declaration = config:get_string("engine/translators/@" .. i) or ""
            local namespace = declaration:match("^table_translator@([%w_.%-]+)$")
            if namespace and not seen[namespace] then
                seen[namespace] = true
                local tag = config:get_string(namespace .. "/tag")
                -- Never attach a second learner to writable custom databases.
                -- stabledb is genuinely read-only; explicit learn-off tables
                -- and the stock read-only custom phrase source are safe to query.
                local readonly = config:get_string(namespace .. "/db_class") == "stabledb"
                    or config:get_bool(namespace .. "/enable_user_dict") == false
                if readonly and (not tag or tag == "" or tag == "abc") then add(namespace) end
            end
            if #tables >= MISSING_MAX_TABLES then break end
        end
    end
    env.exact_tables = tables
    return tables
end

local function is_han_phrase(text, allow_single)
    local count = utf8.len(text)
    if not count or count < (allow_single and 1 or 2) or (allow_single and count > 16) then return false end
    for _, scalar in utf8.codes(text) do
        if not is_han_codepoint(scalar) then return false end
    end
    return true
end

local function omissions(input, segment, env, seen_text, terminal_only, deadline)
    local groups, seen_code = {}, {}
    local tables = exact_tables(env)
    if #tables == 0 then return groups end
    local lookups = 0
    -- Three-code words only try a final key. Longer codes still check the
    -- final gap first and then all interior gaps while the budget lasts.
    local last_gap = terminal_only and #input + 1 or 1
    local lookup_limit = #tables * #LETTERS * (#input + 2 - last_gap)
    for gap = #input + 1, last_gap, -1 do
        local prefix, suffix = input:sub(1, gap - 1), input:sub(gap)
        for letter in LETTERS:gmatch(".") do
            local code = prefix .. letter .. suffix
            if not seen_code[code] then
                seen_code[code] = true
                local hits, hit_set = {}, {}
                for _, translator in ipairs(tables) do
                    if lookups >= lookup_limit or os.clock() >= deadline then
                        if #hits > 0 then groups[#groups + 1] = { code = code, hits = hits } end
                        return groups
                    end
                    lookups = lookups + 1
                    local translation = translator:query(code, segment)
                    if translation then
                        local examined = 0
                        for candidate in translation:iter() do
                            examined = examined + 1
                            local text = candidate.text
                            if supported(candidate) and candidate.type ~= "completion" and not seen_text[text]
                                and not hit_set[text] and is_han_phrase(text) then
                                hit_set[text] = true
                                hits[#hits + 1] = text
                            end
                            if examined >= MISSING_MAX_INSPECTED then break end
                        end
                    end
                end
                if #hits > 0 then groups[#groups + 1] = { code = code, hits = hits } end
            end
        end
    end
    return groups
end

local function build_pool(input, segment, env, short, enhanced, sentence)
    local context = env.engine.context
    -- The host app installs this translator only into 键道6-family schemas; no ID check here.
    if not input or not segment or #input < (enhanced and 2 or (short and 2 or 4)) or #input > 6
        or not input:match("^[a-z]+$") or not segment:has_tag("abc")
        or segment.start ~= 0 or segment._end ~= #input
        or (not sentence and context:get_property("xmjd6_context_features_enabled") ~= "1") then
        return
    end
    local epoch = sentence and sentence.epoch or context:get_property("xmjd6_msime_epoch")
    if epoch == "" then return end
    -- Short codes are also prefixes. Only the Host's delayed request may
    -- trigger the expensive lookups; ordinary typing and top-up stay unchanged.
    if short and context:get_property("xmjd6_msime_short_request") ~= epoch .. "\t" .. input then
        return
    end
    local header = "msime2\t" .. epoch .. "\t" .. input
    local three_code = #input == 3
    local legacy_two_code = #input == 2 and context:get_property("xmjd6_msime_short_request") == epoch .. "\t" .. input
    if enhanced and (context:get_property("xmjd6_msime_enhanced") ~= "1"
        or context:get_property("xmjd6_msime_request_missing") ~= header
        or not has_two_han_context(context, sentence and sentence.previous) or (#input <= 3 and input:match("^[avuio]"))) then return end
    -- A delayed enhanced request can replace the ordinary pool for this code.
    if not enhanced and context:get_property("xmjd6_msime_pool"):sub(1, #header + 1) == header .. "\n" then return end
    local lines = { header }
    local translator = short and env.exact_translator or env.translator
    local seen, count = {}, 0
    local function append(kind, text, code)
        if count >= MAX_POOL or seen[text] then return end
        seen[text] = true
        count = count + 1
        lines[#lines + 1] = kind .. "\t" .. text .. "\t" .. code
    end
    -- The sentence decoder can pick a different homocode or split a tail
    -- across dictionary entries. The actual first row is the scoring baseline.
    if sentence then append("L", sentence.word, input) end
    local function add_missing(groups, limit)
        for depth = 1, MAX_POOL do
            local found = false
            for _, group in ipairs(groups) do
                local text = group.hits[depth]
                if text then
                    found = true
                    if count < limit then append("M", text, group.code or group.codes[depth]) end
                end
            end
            if not found or count >= limit then break end
        end
    end
    local legal_limit = enhanced and (#input == 6 and 72 or MAX_ENHANCED_LEGAL) or MAX_LEGAL
    local groups, by_length, prefix_words = {}, {}, {}
    local deadline = enhanced and (os.clock() + MISSING_SECONDS)
    local function remember_completion(candidate)
        local suffix = (candidate.comment or ""):match("^~?([a-z]+)$")
        if not suffix or #input + #suffix > 6 or seen[candidate.text] or
            prefix_words[candidate.text] or not is_han_phrase(candidate.text) then return end
        local code = input .. suffix
        local group = by_length[#code]
        if not group then
            group = { hits = {}, codes = {} }
            by_length[#code] = group
            groups[#groups + 1] = group
        end
        prefix_words[candidate.text] = true
        group.hits[#group.hits + 1] = candidate.text
        group.codes[#group.codes + 1] = code
    end
    local completion_baseline, saw_exact
    local existing = translator:query(input, segment)
    if existing then
        local inspected = 0
        for candidate in existing:iter() do
            inspected = inspected + 1
            if supported(candidate, short) then
                if enhanced and candidate.type == "completion" then
                    completion_baseline = completion_baseline or candidate.text
                    remember_completion(candidate)
                elseif count < legal_limit then
                    saw_exact = true
                    append("L", candidate.text, input)
                end
            end
            if (not enhanced and (count >= legal_limit or (short and inspected >= MAX_INSPECTED)))
                or (enhanced and (inspected >= PREFIX_INSPECTION_LIMIT or os.clock() >= deadline
                    or (#input == 6 and count >= legal_limit))) then break end
        end
    end
    if enhanced then
        local tables = exact_tables(env)
        -- Query index-backed sources, never enumerate possible two-to-four-key endings.
        for index = 2, #tables do
            if os.clock() >= deadline then break end
            local source = tables[index]
            source.enable_completion = true
            local ok, translation = pcall(source.query, source, input, segment)
            source.enable_completion = false
            if ok and translation then
                local inspected = 0
                for candidate in translation:iter() do
                    if supported(candidate, false) then
                        if candidate.type == "completion" then remember_completion(candidate)
                        elseif count < legal_limit then saw_exact = true; append("L", candidate.text, input) end
                    end
                    inspected = inspected + 1
                    if inspected >= PREFIX_INSPECTION_LIMIT or os.clock() >= deadline
                        or (#input == 6 and count >= legal_limit) then break end
                end
            end
        end
        if #input >= 4 and count == 0 and completion_baseline then append("L", completion_baseline, input) end
    end
    -- A hidden pool must never turn a spelling with no normal candidate into an
    -- automatic first choice. At least one legal baseline is required for scoring.
    if count == 0 or (sentence and #input <= 3 and not saw_exact) then
        context:set_property("xmjd6_msime_pool", "")
        return
    end
    local legal_count = count
    if enhanced and three_code then
        -- Give the legacy bounded exact-suffix pool first access to its slots.
        -- Prefix results may be crowded or have multiple codes for the same word.
        local cap = math.min(MAX_POOL, legal_count + SHORT_MISSING_SLOTS)
        add_missing(omissions(input, segment, env, seen, true, os.clock() + MISSING_SECONDS), cap)
        -- Keep independent headroom for multi-key completions without displacing
        -- legacy suffix candidates or increasing either lookup deadline.
        add_missing(groups, math.min(MAX_POOL, count + 12))
        context:set_property("xmjd6_msime_pool", (count > legal_count or legal_count > 1) and table.concat(lines, "\n") or "")
        return
    end
    if enhanced and #input <= 5 then
        -- Keep the pre-existing one-omission path, including rare exact suffixes.
        local excluded = setmetatable({}, { __index = function(_, text) return seen[text] or prefix_words[text] end })
        local omission_deadline = #input <= 3 and (os.clock() + MISSING_SECONDS) or deadline
        for _, group in ipairs(omissions(input, segment, env, excluded, #input <= 3, omission_deadline)) do
            groups[#groups + 1] = group
        end
    end
    if three_code or (#input == 2 and enhanced and not legacy_two_code) then
        add_missing(groups, math.min(MAX_POOL, legal_count + SHORT_MISSING_SLOTS))
        context:set_property("xmjd6_msime_pool", (count > legal_count or legal_count > 1) and table.concat(lines, "\n") or "")
        return
    end
    local single_typos = short or #input == 2
    local codes, seen_codes = {}, {}
    local function add_code(code, exact)
        if seen_codes[code] then return end
        seen_codes[code] = true
        codes[#codes + 1] = { code = code, exact = exact }
    end
    -- One mistyped key (any surrounding key, any position) or two swapped keys.
    for position = 1, #input do
        local neighbors = NEIGHBORS[input:sub(position, position)] or ""
        for index = 1, #neighbors do
            add_code(input:sub(1, position - 1) .. neighbors:sub(index, index) .. input:sub(position + 1), single_typos)
        end
    end
    for position = 1, #input - 1 do
        local left, right = input:sub(position, position), input:sub(position + 1, position + 1)
        if left ~= right then
            add_code(input:sub(1, position - 1) .. right .. left .. input:sub(position + 2), single_typos)
        end
    end
    -- Removing an extra key must yield a complete code, not more predictions.
    -- Two-key single-character correction never tries a one-letter code.
    if not single_typos then
        for position = 1, #input do
            add_code(input:sub(1, position - 1) .. input:sub(position + 1), true)
        end
    end
    local variants = {}
    for _, variant in ipairs(codes) do
        local hits = {}
        local lookup = variant.exact and env.exact_translator or translator
        local translation = lookup:query(variant.code, segment)
        if translation then
            local inspected = 0
            for candidate in translation:iter() do
                inspected = inspected + 1
                -- The full code, or one key short of it (still typing, like bwwl -> bwwlo).
                -- Longer completions are guesses about keys not yet typed, not typo fixes.
                if supported(candidate, single_typos) and (candidate.type ~= "completion"
                    or (not variant.exact and #((candidate.comment or ""):gsub("[^a-z]", "")) <= 1)) then
                    hits[#hits + 1] = candidate.text
                end
                if inspected >= MAX_INSPECTED then break end
            end
        end
        variants[#variants + 1] = { code = variant.code, hits = hits }
    end
    -- Round-robin prevents one code's many completions from consuming the pool
    -- before the other variants are checked; the model ranks what gets in.
    local reserved = {}
    local neighbor_limit = #groups > 0 and math.max(legal_count, MAX_POOL - MISSING_SLOTS) or MAX_POOL
    for _, group in ipairs(groups) do
        for _, text in ipairs(group.hits) do reserved[text] = true end
    end
    local function add_neighbors()
        for depth = 1, MAX_INSPECTED do
            for _, variant in ipairs(variants) do
                local text = variant.hits[depth]
                if text and not reserved[text] then
                    if count >= neighbor_limit then return end
                    append("C", text, variant.code)
                end
            end
        end
    end
    add_neighbors()
    add_missing(groups, math.min(MAX_POOL, count + MISSING_SLOTS))
    if #groups > 0 and count < MAX_POOL then
        neighbor_limit, reserved = MAX_POOL, {}
        add_neighbors()
    end
    local pool = table.concat(lines, "\n")
    if context:get_property("xmjd6_msime_pool") ~= pool then
        context:set_property("xmjd6_msime_pool", pool)
    end
    -- Nothing is yielded here. The final filter inserts only model-approved
    -- corrections, after completion/simplification filters and deduplication.
end

-- For a different Rime scheme only a real multiword sentence can request a
-- pool. Look up its last spelling in its own read-only dictionary, not the
-- Jiandao tables. A shorter prefix or another composed sentence is not a hit.
local function native_sentence_pool(context, env, segment, code, header, word, enhanced)
    if not env.lookup then return end
    local rows, seen = {header, "L\t" .. word .. "\t" .. code}, {[word] = true}
    local function query(variant, kind, limit)
        local translation = env.lookup:query(variant, segment)
        if not translation then return end
        local inspected = 0
        for candidate in translation:iter() do
            inspected = inspected + 1
            if candidate.start == 0 and candidate._end == #variant
                and (candidate.type == "phrase" or candidate.type == "table")
                and not seen[candidate.text] and is_han_phrase(candidate.text, true) then
                seen[candidate.text] = true
                rows[#rows + 1] = kind .. "\t" .. candidate.text .. "\t" .. variant
                limit = limit - 1
            end
            if inspected >= 32 or limit == 0 or #rows > MAX_POOL then return end
        end
    end
    if enhanced then query(code, "L", 20) end
    if #code >= 4 then
        local deadline = os.clock() + MISSING_SECONDS
        for i = 1, #code do
            for key in (NEIGHBORS[code:sub(i, i)] or ""):gmatch(".") do
                if os.clock() >= deadline or #rows > MAX_POOL then break end
                query(code:sub(1, i - 1) .. key .. code:sub(i + 1), "C", 2)
            end
        end
    end
    context:set_property("xmjd6_msime_pool", #rows > 2 and table.concat(rows, "\n") or "")
end

local function sentence_pool(context, segment, env)
    local snapshot = context:get_property("xmjd6_msime_sentence")
    local header, raw, word, previous = snapshot:match("^([^\n]+)\n([^\n]+)\n([^\n]+)\n(.*)$")
    if not header or header ~= context:get_property("xmjd6_msime_request_missing")
        or raw ~= context.input or segment._end ~= #raw or context.caret_pos ~= #raw
        or context:get_property("xmjd6_msime_sentence_enabled") ~= "1"
        or context:get_option("ascii_mode") then return end
    local epoch, code = header:match("^msime2\t(%d+%.[a-f0-9]+)\t([a-z]+)$")
    if not code or epoch:match("^%d+") ~= context:get_property("xmjd6_msime_epoch")
        or (not env.sentence_only and #code <= 3 and code:match("^[avuio]")) then return end
    local enhanced = context:get_property("xmjd6_msime_enhanced") == "1"
        and has_two_han_context(context, previous)
    -- Query the ordinary tables without mutating the live sentence segment.
    local lookup = Segment(0, #code)
    lookup.tags = { abc = true }
    if env.sentence_only then
        return native_sentence_pool(context, env, lookup, code, header, word, enhanced)
    end
    build_pool(code, lookup, env, #code == 2 and not enhanced, enhanced,
        { epoch = epoch, word = word, previous = previous })
end

local function init(env)
    local config = env.engine.schema and env.engine.schema.config
    local kind = config and config:get_string("xmjd_win_msime/lookup")
    env.sentence_only = kind ~= nil
    if kind then
        local create = kind == "table_translator" and Component.TableTranslator or Component.ScriptTranslator
        local ok, lookup = pcall(create, env.engine, "xmjd_win_msime", kind)
        if ok then env.lookup = lookup end
    else
        env.translator = Component.TableTranslator(env.engine, "translator", "table_translator")
        -- Two-key and deletion variants accept only exact hits.
        env.translator.enable_completion = true
        env.exact_translator = Component.TableTranslator(env.engine, "translator", "table_translator")
        env.exact_translator.enable_completion = false
    end
    local context = env.engine.context
    env.short_request_connection = context.property_update_notifier:connect(function(current, name)
        if name ~= "xmjd6_msime_short_request" and name ~= "xmjd6_msime_request_missing" then return end
        if current:get_property(name) == "" then return end
        local input = current.input
        if not input or not current.composition then return end
        -- Do not rebuild the visible menu while preparing hidden candidates.
        local segment = current.composition:back()
        -- Only the ranker knows whether this was a genuine multiword
        -- first row, with or without a configured affix.
        if current:get_property(name):match("^msime2\t%d+%.") then
            if segment and name == "xmjd6_msime_request_missing" then sentence_pool(current, segment, env) end
        elseif env.sentence_only then
            return
        elseif name == "xmjd6_msime_short_request" and #input == 2 then
            build_pool(input, segment, env, true, false)
        elseif name == "xmjd6_msime_request_missing" and #input >= 2 and #input <= 6 then
            build_pool(input, segment, env, false, true)
        end
    end)
end

local function translate(input, segment, env)
    if env.sentence_only then return end
    build_pool(input, segment, env, false)
end

local function fini(env)
    if env.short_request_connection then env.short_request_connection:disconnect() end
end

return { init = init, func = translate, fini = fini }
