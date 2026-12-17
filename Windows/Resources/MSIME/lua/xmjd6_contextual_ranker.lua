-- Rank legal 星空键道 candidates from local commit-context choices.
-- Only code/context/candidate hashes are persisted; entered text is not stored.
local MAX_HISTORY_ENTRIES = 4096
local CORRECTION_TYPE = "context_correction"
-- A correction ignored this many times in a row (no pick in between) stops showing.
local IGNORES_TO_SUPPRESS = 3
-- Each past pick lowers the required score margin, up to MAX_PICK_BONUS picks.
local MARGIN_PER_PICK = 0.6
local MAX_PICK_BONUS = 3
local CLOSE_SECOND = 1.5

-- Scores are natural-log probabilities, so a lead of log(1.4) means "1.4x as likely".
local function thresholds(context)
    local strength = tonumber(context:get_property("xmjd6_msime_strength")) or 50
    strength = math.max(0, math.min(100, strength)) / 100
    -- The lead over the runner-up is its own setting, in tenths (14 = 1.4x).
    local lead = tonumber(context:get_property("xmjd6_msime_lead")) or 14
    lead = math.max(10, math.min(30, lead)) / 10
    return 4.6 - 3.5 * strength, math.log(lead), 1.5 - strength
end

local function model_scores(context, code)
    local expected = "msime2\t" .. context:get_property("xmjd6_msime_epoch") .. "\t" .. code
    local data = context:get_property("xmjd6_msime_scores")
    local header, body = data:match("^([^\n]+)\n(.*)$")
    if header ~= expected then return {}, {}, {} end
    local scores, corrections, legal = {}, {}, {}
    for row in body:gmatch("[^\n]+") do
        local kind, text, variant, number, gain_value = row:match("^([LC])\t([^\t]+)\t([a-z]+)\t([^\t]+)\t([^\t]+)$")
        local score, gain = tonumber(number), tonumber(gain_value)
        if score and gain and score == score and gain == gain
            and math.abs(score) < 100000 and math.abs(gain) < 100000 then
            scores[text] = score
            if kind == "C" then
                corrections[#corrections + 1] = { text = text, code = variant, score = score, gain = gain }
            else
                legal[text] = true
            end
        end
    end
    return scores, corrections, legal
end

local handlers = setmetatable({}, { __mode = "k" })

local function is_word_codepoint(code)
    return (code >= 0x3400 and code <= 0x9fff)
        or (code >= 0xf900 and code <= 0xfaff)
        or (code >= 0x20000 and code <= 0x3134f)
        or (code >= 48 and code <= 57)
        or (code >= 65 and code <= 90)
        or (code >= 97 and code <= 122)
end

local function recent_context(context, prefix)
    if not prefix and context:get_property("xmjd6_context_features_enabled") == "0" then
        return {}
    end
    local text
    local ok, supplied = pcall(function()
        return context:get_property("xmjd6_before_cursor")
    end)
    if ok and type(supplied) == "string" and string.byte(supplied, 1) == 1 then
        text = string.sub(supplied, 2) .. (prefix or "")
    else
        local history = context and context.commit_history
        if not history then return {} end
        ok, text = pcall(function() return history:latest_text() end)
        if not ok then return {} end
    end
    if type(text) ~= "string" or text == "" then return {} end

    local count = utf8.len(text)
    if not count then return {} end
    local suffixes = {}
    for length = 1, math.min(4, count) do
        local start = utf8.offset(text, -length)
        if not start then break end
        local suffix = string.sub(text, start)
        local valid = true
        for _, code in utf8.codes(suffix) do
            if not is_word_codepoint(code) then valid = false; break end
        end
        if not valid then break end
        suffixes[#suffixes + 1] = { suffix, length * length }
    end
    return suffixes
end

local function hash(value)
    local left, right = 5381, 52711
    for index = 1, #value do
        local byte = string.byte(value, index)
        left = (left * 33 + byte) % 2147483647
        right = (right * 65599 + byte) % 2147483629
    end
    return string.format("%08x%08x", left, right)
end

-- Resolve the deployed schema once. Only match active affix segments backed
-- by a sentence-enabled table in this schema's own dictionary, never the
-- reverse-lookup, English or command namespaces that also have prefixes.
local function sentence_schemes(config)
    local affixes = {}
    if not config then return affixes end
    local function components(section, pattern)
        local path = "engine/" .. section
        local entries, list = config:get_list(path), {}
        for i = 0, (entries and entries.size or 0) - 1 do
            local name = config:get_string(path .. "/@" .. i)
            local namespace = name and name:match(pattern)
            if namespace then list[#list + 1] = namespace end
        end
        return list
    end
    local tags = {}
    local dictionary = config:get_string("translator/dictionary")
    for _, name in ipairs(components("translators", "^(.+_translator@.+)$")) do
        local kind, ns = name:match("^(.-)@(.+)$")
        if (kind == "table_translator" or kind == "script_translator" or kind == "r10n_translator")
            and dictionary and config:get_string(ns .. "/dictionary") == dictionary
            and config:get_bool(ns .. "/enable_sentence") ~= false then
            tags[config:get_string(ns .. "/tag") or ns] = true
        end
    end
    for _, ns in ipairs(components("segmentors", "^affix_segmentor@(.+)$")) do
        local tag = config:get_string(ns .. "/tag") or ns
        local prefix = config:get_string(ns .. "/prefix")
        if tags[tag] and prefix and prefix ~= "" and not prefix:find("%c") then
            -- The schema's sentence_mode_enabled switch only injects
            -- separators; the live tag and decoder define the actual mode.
            affixes[#affixes + 1] = { tag = tag, prefix = prefix }
        end
    end
    return affixes
end

local function sentence_affix(env, segment, raw)
    for _, affix in ipairs(env.sentence_affixes or {}) do
        if segment:has_tag(affix.tag) and segment.start >= #affix.prefix
            and raw:sub(1, #affix.prefix) == affix.prefix then return affix end
    end
end

-- Keep a user-delimited tail together if the decoder split it across
-- multiple entries. For uninterrupted input, take the actual last word,
-- never a guessed two-to-six-key suffix of a longer dictionary entry.
local function sentence_tail(sentence, body, text, delimiters)
    local lengths, entries = sentence.word_lengths, sentence.entrys
    if #entries < 2 or #lengths ~= #entries then return end
    local total, words = 0, {}
    for i, entry in ipairs(entries) do
        if lengths[i] <= 0 or entry.text == "" then return end
        total = total + lengths[i]
        words[i] = entry.text
    end
    if total ~= #body or table.concat(words) ~= text then return end
    local width = lengths[#entries]
    for i = #body, 1, -1 do
        if delimiters:find(body:sub(i, i), 1, true) then
            if #body - i <= 6 then width = #body - i end
            break
        end
    end
    if width < 2 or width > 6 then return end
    local consumed = 0
    for i = #entries, 2, -1 do
        consumed = consumed + lengths[i]
        if consumed == width then
            return body:sub(-width), table.concat(words, "", i), table.concat(words, "", 1, i - 1)
        end
        if consumed > width then return end
    end
end

local function sentence_target(env, context, segment, head, raw, affix, sentence)
    local offset = affix and #affix.prefix or 0
    if not head or context:get_option("ascii_mode")
        or context.caret_pos ~= #raw or segment._end ~= #raw or raw:find("%c")
        or head.start ~= segment.start or head._end ~= segment._end or #raw > 4096 then return end
    -- An ordinary stream must not also be a recognizer command or a
    -- reverse-lookup segment, even when a custom schema retains "abc".
    if not affix then
        for tag in pairs(segment.tags or {}) do
            if tag ~= "abc" then return end
        end
    end
    local body = raw:sub(segment.start + 1)
    local code, word, prefix
    if sentence then
        code, word, prefix = sentence_tail(sentence, body, head.text, env.sentence_delimiters)
    elseif (affix or segment.start > 0) and (head.type == "table" or head.type == "user_table"
        or head.type == "completion" or head.type == "candidate_order" or (env.sentence_only and head.type == "phrase")) then
        code, word, prefix = body, head.text, ""
    end
    if not code or not code:match("^[a-z]+$") or #code < 2 or #code > 6
        or word == "" or word:find("%c") or utf8.len(word) > 16 then return end

    -- Previously selected segments provide context, but Rime itself commits
    -- them. Only the prefix INSIDE the current segment belongs in the new row.
    local previous = ""
    if segment.start > offset then
        local covered = offset
        for _, prior in ipairs(context.composition:toSegmentation():get_segments()) do
            if prior.start >= segment.start then break end
            if prior._end > offset then
                if prior.start ~= covered or (prior.status ~= "kSelected" and prior.status ~= "kConfirmed")
                    or not (prior:has_tag("abc") or (affix and prior:has_tag(affix.tag))) then return end
                local selected = prior:get_selected_candidate()
                if not selected or selected._end ~= prior._end then return end
                previous = previous .. selected.text
                covered = prior._end
            end
        end
        if covered ~= segment.start or previous == "" then return end
    end
    previous = previous .. prefix
    if previous:find("%c") or (env.sentence_only and previous == "") then return end
    previous = previous:sub(utf8.offset(previous, -64) or 1)
    local token = hash(table.concat({ raw, segment.start, previous, head.text }, "\0"))
    local header = "msime2\t" .. context:get_property("xmjd6_msime_epoch") .. "." .. token .. "\t" .. code
    return { code = code, header = header, word = word, prefix = prefix, previous = previous,
        snapshot = table.concat({ header, raw, word, previous }, "\n") }
end

local function preference_key(code, suffix, candidate)
    return "v1_" .. hash(code .. "\0" .. suffix .. "\0" .. candidate)
end

-- Feedback on shown corrections, keyed by typed code + correction text (hashed).
-- shortcut: fb1_ keys are never trimmed; they only grow with distinct corrections
-- that were actually shown, and the settings reset erases them. Add ticks if needed.
local function feedback_key(code, text)
    return "fb1_" .. hash(code .. "\0" .. text)
end

local function read_feedback(env, code, text)
    local key, value = feedback_key(code, text), nil
    if env.db then
        local ok, stored = pcall(function() return env.db:fetch(key) end)
        if ok then value = stored end
    else
        value = env.memory[key]
    end
    local picks, ignores = tostring(value or ""):match("^(%d+),(%d+)$")
    return tonumber(picks) or 0, tonumber(ignores) or 0
end

local function write_feedback(env, code, text, picks, ignores)
    local key = feedback_key(code, text)
    local value = math.min(picks, 10000) .. "," .. math.min(ignores, 10000)
    if env.db then
        pcall(function() env.db:update(key, value) end)
    else
        env.memory[key] = value
    end
end

-- Any commit while a correction is shown is feedback: choosing it counts a pick
-- and clears the ignore streak; committing anything else counts an ignore.
local function learn_feedback(env, context)
    local shown = env.shown
    env.shown = nil
    if not shown or shown.code ~= context.input then return end
    local chosen = context:get_selected_candidate()
    local chosen_text = chosen and chosen.type == CORRECTION_TYPE and chosen.text or nil
    for _, text in ipairs(shown) do
        local picks, ignores = read_feedback(env, shown.code, text)
        if text == chosen_text then
            write_feedback(env, shown.code, text, picks + 1, 0)
        else
            write_feedback(env, shown.code, text, picks, ignores + 1)
        end
    end
end

-- The settings button bumps this token; erase every learned key once per new value.
local function apply_reset(env, context)
    local token = context:get_property("xmjd6_learning_reset")
    if token == "" or token == env.reset_token then return end
    env.reset_token = token
    env.memory = {}
    if not env.db then return end
    local ok, stored = pcall(function() return env.db:fetch("_reset_token") end)
    if ok and stored == token then return end
    local keys = {}
    pcall(function()
        local accessor = env.db:query("")
        if not accessor then return end
        for key in accessor:iter() do keys[#keys + 1] = key end
    end)
    for _, key in ipairs(keys) do pcall(function() env.db:erase(key) end) end
    pcall(function() env.db:update("_reset_token", token) end)
    env.tick = 0
end

local function preference_count(env, code, contexts, text)
    if #contexts == 0 then return 0 end
    local score = 0
    if not env.db then
        for _, item in ipairs(contexts) do
            score = score + (env.memory[preference_key(code, item[1], text)] or 0) * item[2]
        end
        return score
    end
    for _, item in ipairs(contexts) do
        local ok, value = pcall(function()
            return env.db:fetch(preference_key(code, item[1], text))
        end)
        if ok then score = score + (tonumber(value) or 0) * item[2] end
    end
    return score
end

local function trim_history(env)
    if not env.db then return end
    local items = {}
    local ok = pcall(function()
        local accessor = env.db:query("")
        if not accessor then return end
        for key in accessor:iter() do
            if string.sub(key, 1, 3) == "v1_" then
                local tick = tonumber(env.db:fetch("_tick_" .. key)) or 0
                items[#items + 1] = { key = key, tick = tick }
            end
        end
    end)
    if not ok or #items <= MAX_HISTORY_ENTRIES then return end
    table.sort(items, function(left, right) return left.tick < right.tick end)
    for index = 1, #items - MAX_HISTORY_ENTRIES do
        local key = items[index].key
        pcall(function() env.db:erase(key) end)
        pcall(function() env.db:erase("_tick_" .. key) end)
    end
end

local function learn_selection(env, context)
    if env.sentence_only then return end
    local candidate = context:get_selected_candidate()
    if not candidate then return end
    local code = context.input or ""
    if #code < 1 or #code > 6 or not string.match(code, "^[a-z]+$") then return end

    local segment = context.composition and context.composition:back()
    if not segment or not segment:has_tag("abc") or segment.start > 0
        or context:get_property("xmjd6_msime_sentence") ~= "" then return end
    local contexts = recent_context(context)
    if #contexts == 0 then return end

    local previous_tick = env.tick
    for _, item in ipairs(contexts) do
        local key = preference_key(code, item[1], candidate.text)
        local ok, value = pcall(function() return env.db and env.db:fetch(key) end)
        local count = ok and (tonumber(value) or 0) or 0
        if env.db then
            env.tick = env.tick + 1
            pcall(function() env.db:update(key, tostring(math.min(count + 1, 10000))) end)
            pcall(function() env.db:update("_tick_" .. key, tostring(env.tick)) end)
        else
            env.memory[key] = math.min((env.memory[key] or 0) + 1, 10000)
        end
    end

    if env.db then
        pcall(function() env.db:update("_next_tick", tostring(env.tick)) end)
        if math.floor(previous_tick / 256) ~= math.floor(env.tick / 256) then
            trim_history(env)
        end
    end
end

local function has_two_han_context(context, previous)
    local text = context:get_property("xmjd6_before_cursor"):sub(2) .. previous
    local count = 0
    for _, c in utf8.codes(text:sub(utf8.offset(text, -64) or 1)) do
        if (c >= 0x3400 and c <= 0x9fff) or (c >= 0xf900 and c <= 0xfaff)
            or (c >= 0x20000 and c <= 0x323af) then count = count + 1 end
        if count >= 2 then return true end
    end
    return false
end

local function enhanced_han_count(text)
    local count = 0
    if not utf8.len(text) then return 0 end
    for _, c in utf8.codes(text) do
        if (c >= 0x3400 and c <= 0x9fff) or (c >= 0xf900 and c <= 0xfaff)
            or (c >= 0x20000 and c <= 0x323af) then count = count + 1
        else return 0 end
    end
    return count
end

-- Share the existing confidence thresholds, prefix validation and legacy
-- three-key priority between plain enhanced candidates and sentence tails.
local function choose_second(env, context, code, first, visible, sentence)
    local rows = context:get_property("xmjd6_msime_scores")
    local header, body = rows:match("^([^\n]+)\n(.*)$")
    if header ~= context:get_property("xmjd6_msime_request_missing") or not body
        or context:get_option("jffh") or context:get_option("mars")
        or context:get_option("tofu") or context:get_option("embeded_cands") then
        return
    end
    local recommend = not sentence or sentence.enhanced
    local exact, choices = {}, {}
    local short = #code <= 3
    local single_typos = #code == 2 and context:get_property("xmjd6_msime_short_request")
        == header:sub(#"msime2\t" + 1)
    local function valid_missing(variant)
        if #variant <= #code or #variant > 6 then return false end
        if variant:sub(1, #code) == code then return true end
        if short or #variant ~= #code + 1 then return false end
        for i = 1, #variant do
            if variant:sub(1, i - 1) .. variant:sub(i + 1) == code then return true end
        end
        return false
    end
    for row in body:gmatch("[^\n]+") do
        local kind, text, variant, raw_score, raw_gain = row:match(
            "^([LCM])\t([^\t]+)\t([a-z]+)\t([^\t]+)\t([^\t]+)$")
        local score, gain = tonumber(raw_score), tonumber(raw_gain)
        if score and gain and math.abs(score) < 100000 and math.abs(gain) < 100000 then
            local entry = { text = text, score = score, gain = gain, kind = kind, variant = variant }
            if kind == "L" and variant == code then
                exact[text] = entry
            elseif (kind == "C" and (not short or single_typos)) or
                (recommend and kind == "M" and valid_missing(variant)) then
                choices[#choices + 1] = entry
            end
        end
    end

    local first_word = sentence and sentence.word or (first and first.text)
    local page_size = (env.engine.schema and env.engine.schema.page_size) or 5
    local baseline = first_word and exact[first_word]
    if not baseline or page_size < 2 then return end
    if not sentence and first.type ~= "table" and first.type ~= "completion"
        and first.type ~= "user_table" and first.type ~= "candidate_order" then return end
    for text, candidate in pairs(exact) do
        if recommend and text ~= first_word and enhanced_han_count(text) >= (env.sentence_only and 1 or 2) then
            candidate.kind = "R"
            choices[#choices + 1] = candidate
        end
    end
    local contexts = recent_context(context, sentence and sentence.previous)
    local margin, separation, min_gain = thresholds(context)
    if short then separation = math.max(separation, 0.25) end
    local eligible = {}
    for _, item in ipairs(choices) do
        local recommendation = item.kind ~= "C"
        if item.text ~= first_word and (recommendation or not visible[item.text]) then
            local preference = math.max(0, preference_count(env, code, contexts, item.text))
            item.rank = item.score + math.min(1.05, 0.35 * math.log(1 + preference))
            if recommendation then
                item.rank = item.rank + math.min(3, math.max(0, item.gain)) * 0.3
                    - (item.kind == "M" and 0.25 or 0)
            end
            local picks, ignores = read_feedback(env, code, item.text)
            local needed = recommendation and math.max(0.9, margin * 0.5) or margin
            local hard_margin = (short and (recommendation and 1.25 or 4.6)) or 0
            local own_margin = math.max(hard_margin, needed - MARGIN_PER_PICK * math.min(picks, MAX_PICK_BONUS))
            local floor = recommendation and math.max(short and 1.0 or 0.9, min_gain)
                or (short and math.max(1.5, min_gain) or min_gain)
            if ignores < IGNORES_TO_SUPPRESS and item.rank >= baseline.score + own_margin and item.gain >= floor then
                eligible[#eligible + 1] = item
            end
        end
    end
    table.sort(eligible, function(a, b)
        if a.rank ~= b.rank then return a.rank > b.rank end
        return a.text < b.text
    end)
    local function clear_winner(best, runner)
        if not best or not runner then return best end
        local required_lead = short and best.kind == "C" and math.max(separation, math.log(2)) or separation
        if best.rank - runner.rank >= required_lead then return best end
    end
    local best
    if #code == 3 then
        -- Preserve a confident result from the original one-final-key path.
        -- Newly admitted homocodes and longer prefixes are a fallback.
        local legacy, runner
        for _, entry in ipairs(eligible) do
            if entry.kind == "M" and #entry.variant == 4 then
                if legacy then runner = entry; break end
                legacy = entry
            end
        end
        best = clear_winner(legacy, runner)
    end
    best = best or clear_winner(eligible[1], eligible[2])
    if best then return best.text, best.kind == "C" and "〔纠错〕" or "〔推荐〕" end
end

local function enhanced_filter(input, env, context, segment, code)
    local ordered, visible = {}, {}
    for candidate in input:iter() do
        ordered[#ordered + 1] = candidate
        visible[candidate.text] = true
    end
    local best, label = choose_second(env, context, code, ordered[1], visible)
    if best then env.shown = { best, code = code } end
    for position, candidate in ipairs(ordered) do
        if position == 1 or not best or candidate.text ~= best then yield(candidate) end
        if best and position == 1 then
            yield(Candidate(CORRECTION_TYPE, segment.start, segment._end, best, label))
        end
    end
end

local function set_sentence_snapshot(context, value)
    if context:get_property("xmjd6_msime_sentence") ~= value then
        context:set_property("xmjd6_msime_sentence", value)
    end
end

local function sentence_filter(input, env, context, segment, raw, affix)
    -- Translation is a lazy, consuming iterator. Inspect the real first
    -- candidate, then either replay it to the ordinary filter or handle a
    -- verified sentence without touching partial/manual candidates.
    local iter, state, last = input:iter()
    local head = iter(state, last)
    local ok, sentence = pcall(function() return head:get_genuine():to_sentence() end)
    if not ok then sentence = nil end
    if not affix and segment.start == 0 and not sentence and head and head.type ~= "sentence" then
        set_sentence_snapshot(context, "")
        return { iter = function()
            local prev
            return function()
                if prev then prev = iter(state, prev) else prev = head end
                return prev
            end
        end }
    end
    local valid, target = pcall(sentence_target, env, context, segment, head, raw, affix, sentence)
    if not valid then target = nil end
    set_sentence_snapshot(context, target and target.snapshot or "")
    if not head then return end
    local start, stop = segment.start, segment._end
    local suggestion
    if target and context:get_property("xmjd6_msime_request_missing") == target.header then
        target.enhanced = context:get_property("xmjd6_msime_enhanced") == "1"
            and has_two_han_context(context, target.previous)
        local text, label = choose_second(env, context, target.code, head, {}, target)
        if text then suggestion = Candidate(CORRECTION_TYPE, start, stop, target.prefix .. text, label) end
    end
    yield(head)
    if suggestion then yield(suggestion) end
    for candidate in iter, state, head do
        if not suggestion or candidate.start ~= start or candidate._end ~= stop
            or candidate.text ~= suggestion.text then yield(candidate) end
    end
end

local function filter(input, env)
    local context = env.engine.context
    if not context then
        for candidate in input:iter() do yield(candidate) end
        return
    end
    env.shown = nil
    apply_reset(env, context)

    local segment = context.composition and context.composition:back()
    local code = context.input or ""
    if context:get_property("xmjd6_msime_sentence_enabled") == "1" then
        local affix = segment and sentence_affix(env, segment, code)
        local direct = segment and segment:has_tag("abc")
            and (env.sentence_stream or #code > 6 or segment.start > 0)
        if affix or direct then
            input = sentence_filter(input, env, context, segment, code, affix)
            if not input then return end
        else
            set_sentence_snapshot(context, "")
        end
    end
    local short = #code == 2
    if env.sentence_only or not segment or not segment:has_tag("abc")
        or #code < 1 or #code > 6
        or not string.match(code, "^[a-z]+$") then
        for candidate in input:iter() do yield(candidate) end
        return
    end

    if context:get_property("xmjd6_context_features_enabled") ~= "1" then
        for candidate in input:iter() do yield(candidate) end
        return
    end

    local enhanced = #code >= 2 and context:get_property("xmjd6_msime_enhanced") == "1"
    local gate = "msime2\t" .. context:get_property("xmjd6_msime_epoch") .. "\t" .. code
    if enhanced and context:get_property("xmjd6_msime_request_missing") == gate then
        enhanced_filter(input, env, context, segment, code)
        return
    elseif #code == 3 or (short and context:get_property("xmjd6_msime_short_request") ~=
        context:get_property("xmjd6_msime_epoch") .. "\t" .. code) then
        for candidate in input:iter() do yield(candidate) end
        return
    end
    local contexts = recent_context(context)
    local neural, alternatives, legal = model_scores(context, code)
    env.neural_scores = neural
    if #alternatives == 0 then
        for candidate in input:iter() do yield(candidate) end
        return
    end
    local batch = {}
    for candidate in input:iter() do batch[#batch + 1] = candidate end

    -- Keep every ordinary candidate in the scheme's order. The neural model
    -- adds corrections; it never reshuffles legal words or aux codes.
    local ordered = batch

    -- Corrections are generated here, after the user's normal completion and
    -- simplification filters, so those filters cannot silently truncate the pool.
    local visible, first_legal, baseline, baseline_exact = {}, nil, nil, nil
    for position, candidate in ipairs(ordered) do
        visible[candidate.text] = true
        if (not short or legal[candidate.text]) and (candidate.type == "table"
            or (candidate.type == "completion" and not short) or candidate.type == "user_table") then
            first_legal = first_legal or position
            local score = neural[candidate.text]
            if score then
                baseline = math.max(baseline or score, score)
                -- Predictions for untyped keys should not outbid exact words.
                if candidate.type ~= "completion" then
                    baseline_exact = math.max(baseline_exact or score, score)
                end
            end
        end
    end
    baseline = baseline_exact or baseline
    -- No length veto: four keys spell 2-char full codes and 4-char idioms alike
    -- (dhsd is 丢魂丧胆, a slip for 带伞). The sentence decides via score and gain.
    local eligible = {}
    for _, candidate in ipairs(alternatives) do
        if not visible[candidate.text] then
            local count = preference_count(env, code, contexts, candidate.text)
            candidate.preference = math.max(0, count)
            -- Keep the Windows two-key mode's model confidence floor: its
            -- history may break ties, but may not turn a weak guess into a hit.
            local bonus = short and 0 or math.min(1.05, 0.35 * math.log(1 + candidate.preference))
            candidate.rank = candidate.score + bonus
            eligible[#eligible + 1] = candidate
        end
    end
    table.sort(eligible, function(left, right)
        if left.rank ~= right.rank then return left.rank > right.rank end
        if short and left.preference ~= right.preference then return left.preference > right.preference end
        return left.text < right.text
    end)
    local suggestions = {}
    local best, runner_up = eligible[1], eligible[2]
    if best and first_legal and (not short or first_legal == 1)
        and neural[ordered[first_legal].text] and baseline then
        local margin, separation, min_gain = thresholds(context)
        if short then
            separation = math.max(separation, math.log(2))
            min_gain = math.max(min_gain, 1.5)
        end
        local function passes(candidate)
            local picks, ignores = read_feedback(env, code, candidate.text)
            local own_margin = math.max(short and 4.6 or 0,
                margin - MARGIN_PER_PICK * math.min(picks, MAX_PICK_BONUS))
            return ignores < IGNORES_TO_SUPPRESS and candidate.rank >= baseline + own_margin
                and candidate.gain >= min_gain
        end
        if passes(best) then
            local lead = runner_up and (best.rank - runner_up.rank)
            local close_second = not short and runner_up and lead <= CLOSE_SECOND and passes(runner_up)
            if close_second or not runner_up or lead >= separation then
                suggestions[1] = best.text
                if close_second then suggestions[2] = runner_up.text end
                suggestions.code = code
                env.shown = suggestions
            end
        end
    end
    for position, candidate in ipairs(ordered) do
        yield(candidate)
        if position == first_legal then
            for _, text in ipairs(suggestions) do
                yield(Candidate(CORRECTION_TYPE, segment.start, segment._end, text, "〔纠错〕"))
            end
        end
    end
end

local function init(env)
    env.memory = {}
    env.db = nil
    env.tick = 0
    pcall(function()
        env.db = UserDb("xmjd6_contextual_ranker", "userdb")
        if env.db then
            env.db:open()
            env.tick = tonumber(env.db:fetch("_next_tick")) or 0
        end
    end)

    local context = env.engine.context
    local config = env.engine.schema and env.engine.schema.config
    env.sentence_affixes = sentence_schemes(config)
    env.sentence_only = config and config:get_string("xmjd_win_msime/lookup") ~= nil
    env.sentence_stream = env.sentence_only or (config and config:get_bool("translator/enable_sentence"))
    env.sentence_delimiters = config and config:get_string("speller/delimiter") or " '"
    if context and context.property_update_notifier then
        env.property_connection = context.property_update_notifier:connect(function(current, name)
            if (name == "xmjd6_before_cursor" or name == "xmjd6_msime_scores"
                or name == "xmjd6_context_features_enabled") and current:is_composing() then
                current:refresh_non_confirmed_composition()
            end
        end)
    end
    if context and context.select_notifier and not handlers[context] then
        local callback = function(current)
            learn_selection(env, current)
        end
        env.select_handler = callback
        env.select_connection = context.select_notifier:connect(callback)
        handlers[context] = callback
        -- Top-up commits never fire select_notifier, so feedback listens to commits.
        if context.commit_notifier then
            env.commit_connection = context.commit_notifier:connect(function(current)
                learn_feedback(env, current)
                if current:get_property("xmjd6_msime_sentence") ~= "" then
                    current:set_property("xmjd6_msime_sentence", "")
                end
            end)
        end
    end
end

local function fini(env)
    local context = env.engine and env.engine.context
    if context and env.property_connection then
        pcall(function() env.property_connection:disconnect() end)
    end
    if context and env.select_connection then
        pcall(function() env.select_connection:disconnect() end)
        handlers[context] = nil
    end
    if env.commit_connection then
        pcall(function() env.commit_connection:disconnect() end)
    end
    if env.db then pcall(function() env.db:close() end) end
    env.memory = nil
end

return { init = init, func = filter, fini = fini }
