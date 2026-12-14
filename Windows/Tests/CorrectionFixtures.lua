local translator = assert(load(translator_source, "@translator"))()
local ranker = assert(load(ranker_source, "@ranker"))()

local function notifier()
    return {
        connect = function(self, callback)
            self.callback = callback
            return { disconnect = function() end }
        end,
    }
end
local function candidates(items)
    return { iter = function()
        local index = 0
        return function() index = index + 1; return items[index] end
    end }
end
function Candidate(kind, _, _, text, comment)
    return { type = kind, text = text, comment = comment }
end

local function fixture(code)
    local properties = {
        xmjd6_msime_epoch = "19",
        xmjd6_context_features_enabled = "1",
        xmjd6_before_cursor = "\1请记得带好",
    }
    local segment = { start = 0, _end = #code, has_tag = function(_, tag) return tag == "abc" end }
    local context = {
        input = code, composition = { back = function() return segment end },
        property_update_notifier = notifier(), select_notifier = notifier(), commit_notifier = notifier(),
        get_property = function(_, name) return properties[name] or "" end,
        get_option = function() return false end,
        set_property = function(_, name, value) properties[name] = value end,
        get_selected_candidate = function(self) return self.selected end,
    }
    return { engine = { context = context } }, context, segment, properties
end

do
    local env, context, segment, properties = fixture("aabc")
    local queries = {}
    Component = { TableTranslator = function()
        return { query = function(self, code)
            queries[code] = (queries[code] or 0) + 1
            if code == "aabc" then return candidates({ Candidate("table", 0, 4, "正常词") }) end
            if code == "abc" then
                assert(not self.enable_completion, "deletions must query the exact translator")
                return candidates({ Candidate("table", 0, 4, "多键修正"), Candidate("completion", 0, 4, "猜测续码", "x") })
            end
        end }
    end }
    translator.init(env)
    translator.func(context.input, segment, env)
    assert(queries.abc == 1, "duplicate deletion variant queried twice")
    assert(properties.xmjd6_msime_pool:find("\nC\t多键修正\tabc", 1, true), "deleted-key candidate missing")
    assert(not properties.xmjd6_msime_pool:find("猜测续码", 1, true), "completion leaked from a deletion")
    translator.fini(env)
end

local function score(properties, code, rows)
    properties.xmjd6_msime_scores = "msime2\t19\t" .. code .. "\n" .. rows
end

local function filter(env, rows)
    local seen = {}
    yield = function(candidate) seen[#seen + 1] = candidate.text end
    ranker.func(candidates(rows), env)
    return table.concat(seen, "|")
end

do
    local env, context, _, properties = fixture("aabc")
    ranker.init(env)
    local rows = {
        Candidate("completion", 0, 4, "续码词"),
        Candidate("table", 0, 4, "正常词"),
        Candidate("table", 0, 4, "另一个普通词"),
    }
    score(properties, context.input, "L\t续码词\taabc\t-2\t0\nL\t正常词\taabc\t-10\t0\n"
        .. "C\t纠错甲\tabc\t-5\t2\nC\t纠错乙\tabc\t-5.5\t2\nC\t纠错丙\tabc\t-5.6\t2")
    assert(filter(env, rows) == "续码词|纠错甲|纠错乙|正常词|另一个普通词",
        "exact scores, two suggestions and ordinary ordering must all be preserved")
    context.selected = Candidate("context_correction", 0, 4, "纠错乙")
    context.commit_notifier.callback(context)
    local feedback = {}
    for key, value in pairs(env.memory) do
        if key:sub(1, 4) == "fb1_" then feedback[value] = true end
    end
    assert(feedback["0,1"] and feedback["1,0"], "both corrections must receive feedback")
    context.select_notifier.callback(context)
    assert(filter(env, rows) == "续码词|纠错乙|纠错甲|正常词|另一个普通词",
        "learned context must affect a non-tied model score")
    ranker.fini(env)
end

do
    local env, context, _, properties = fixture("gh")
    ranker.init(env)
    properties.xmjd6_msime_short_request = "19\tgh"
    local rows = { Candidate("table", 0, 2, "红") }
    score(properties, "gh", "L\t红\tgh\t-10\t0\nC\t月\tgv\t-5.6\t3")
    for _ = 1, 4 do
        context.selected = Candidate("context_correction", 0, 2, "月")
        context.select_notifier.callback(context)
    end
    assert(filter(env, rows) == "红", "learning must not relax the Windows two-key hard confidence floor")
    score(properties, "gh", "L\t红\tgh\t-10\t0\nC\t月\tgv\t-4.5\t3\nC\t光\tgm\t-5.3\t3")
    assert(filter(env, rows) == "红|月", "two-key mode must still show at most one correction")
    ranker.fini(env)
end

do
    local env, context, segment, properties = fixture("xbk")
    local queried = {}
    Component = { TableTranslator = function()
        return { query = function(self, code)
            queried[#queried + 1] = code
            assert(code == "xbk" or not self.enable_completion, "legacy one-key lookup must be exact")
            if code == "xbk" then
                local rows = { Candidate("table", 0, 3, "想不开") }
                for index = 1, 30 do
                    rows[#rows + 1] = Candidate("completion", 0, 3, "星" .. utf8.char(0x4e00 + index), "~abc")
                end
                return candidates(rows)
            end
            if code == "xbko" then return candidates({ Candidate("table", 0, 4, "星巴克") }) end
            if code == "xabk" then error("three keys must not insert an interior letter") end
        end }
    end }
    translator.init(env)
    translator.func(context.input, segment, env)
    assert(#queried == 0, "typing the third key must not do hidden lookups")
    properties.xmjd6_msime_enhanced = "1"
    properties.xmjd6_msime_request_missing = "msime2\t19\txbk"
    context.property_update_notifier.callback(context, "xmjd6_msime_request_missing")
    assert(properties.xmjd6_msime_pool:find("\nM\t星巴克\txbko", 1, true), "real one-key suffix not queried")
    assert(properties.xmjd6_msime_pool:find("\nM\t星" .. utf8.char(0x4e01) .. "\txbkabc", 1, true),
        "longer completions should still have room")
    for _, code in ipairs(queried) do
        assert(code == "xbk" or code:match("^xbk[a-z]$"), "nonterminal lookup on short code")
    end
    assert(#queried == 27, "one lookup for baseline and 26 bounded suffixes")
    translator.fini(env)
    ranker.init(env)
    local ordinary = { Candidate("table", 0, 3, "想不开"), Candidate("table", 0, 3, "其它词"),
        Candidate("completion", 0, 3, "星巴克"), Candidate("candidate_order", 0, 3, "星巴克") }
    score(properties, "xbk", "L\t想不开\txbk\t-5.54\t-1.4\nM\t星巴克\txbko\t-3.28\t1.14"
        .. "\nM\t较长近分\txbkav\t-3.26\t1.14"
        .. "\nM\t无效漏键\txabk\t0\t9\nC\t无效邻键\txhk\t0\t9")
    local out = {}
    yield = function(candidate) out[#out + 1] = candidate end
    ranker.func(candidates(ordinary), env)
    assert(#out == 3 and out[1] == ordinary[1] and out[2].text == "星巴克" and out[2].comment == "〔推荐〕"
        and out[3] == ordinary[2], "real suffix must be the only promoted candidate and retain ordinary order")
    properties.xmjd6_msime_request_missing = ""
    assert(filter(env, ordinary) == "想不开|其它词|星巴克|星巴克", "an expired request must not alter candidates")
    ranker.fini(env)
end


-- Use the same full-code fixture at each typed length. With six keys the
-- recommendation is an exact homocode intentionally absent from the menu.
for _, code in ipairs({ "gy", "gyx", "gyxb", "gyxbv", "gyxbvo" }) do
    local env, context, segment, properties = fixture(code)
    local full, lookups = "gyxbvo", 0
    Component = { TableTranslator = function()
        return { query = function(self, requested)
            lookups = lookups + 1
            if requested ~= code then return end
            local rows = { Candidate("table", 0, #code, "工薪") }
            for i = 1, 20 do rows[#rows + 1] = Candidate("table", 0, #code, "低权词" .. i) end
            if code == full then rows[#rows + 1] = Candidate("table", 0, #code, "攻心")
            elseif self.enable_completion then
                rows[#rows + 1] = Candidate("completion", 0, #code, "攻心", "~" .. full:sub(#code + 1))
                rows[#rows + 1] = Candidate("completion", 0, #code, "超出六键", "~abcdefgh")
            end
            return candidates(rows)
        end }
    end }
    translator.init(env)
    translator.func(code, segment, env)
    local original_pool = properties.xmjd6_msime_pool or ""
    assert(not original_pool:find("攻心", 1, true), "disabled feature exposed hidden candidate")
    assert(#code > 3 or lookups == 0, "short code did work before its pause")
    properties.xmjd6_msime_enhanced = "1"
    properties.xmjd6_msime_request_missing = "msime2\t19\t" .. code
    context.property_update_notifier.callback(context, "xmjd6_msime_request_missing")
    local kind = code == full and "L" or "M"
    assert(properties.xmjd6_msime_pool:find("\n" .. kind .. "\t攻心\t" .. full, 1, true), code .. ": missing hidden row")
    assert(not properties.xmjd6_msime_pool:find("超出六键", 1, true))
    ranker.init(env)
    local rows = { Candidate("table", 0, #code, "工薪"), Candidate("table", 0, #code, "原次选") }
    local scored = "L\t工薪\t" .. code .. "\t-10\t0\n" .. kind .. "\t攻心\t" .. full
    score(properties, code, scored .. "\t-9.9\t0")
    assert(filter(env, rows) == "工薪|原次选", "weak model signal changed the candidate list")
    score(properties, code, scored .. "\t-1\t6")
    local out = {}
    yield = function(candidate) out[#out + 1] = candidate end
    ranker.func(candidates(rows), env)
    assert(#out == 3 and out[1] == rows[1] and out[2].text == "攻心"
        and out[2].comment == "〔推荐〕" and out[3] == rows[2], code .. ": original ordering or recommendation failed")
    properties.xmjd6_msime_request_missing = "msime2\t18\t" .. code
    assert(filter(env, rows) == "工薪|原次选", code .. ": expired lease returned recommendation")
    ranker.fini(env)
    translator.fini(env)
end
