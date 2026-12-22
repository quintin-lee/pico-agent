#include "application/skill/usecases.h"
#include "domain/skill/entity.h"
#include "infrastructure/repositories/skill_repo_impl.h"
#include "common/db.h"
#include <stddef.h>

/* --- 4 Default Built-in Financial Domain Skills --- */

static const mf_skill_t S_DEFAULT_SKILLS[] = {
    {.name = "financial-health-auditor",
     .description =
         "全面审计家庭与个人财务健康度：流动性资金覆盖月数、负债收入比、月均储蓄率与风险诊断。",
     .category = "finance",
     .tags = "finance,cashflow,health,debt",
     .license = "MIT",
     .compatibility = "minefolio >= 1.0",
     .enabled = 1,
     .backend = MF_SKILL_BACKEND_LOCAL,
     .is_builtin = 1,
     .instructions_l2 =
         "# 金融健康全面审计专家 (Financial Health Auditor)\n\n"
         "## 角色与职责\n"
         "你是一位严谨的注册理财规划师（CFP），专注于基于用户真实账本流水、资产结构与负债状况进行客"
         "观财务体检。\n\n"
         "## 审计诊断标准\n"
         "1. **流动性应急金（Liquidity Cushion）**：\n"
         "   - 计算：现金+活期银行卡余额 / 最近 3 个月月均总支出。\n"
         "   - 评分：<3 个月为「高危(D)」，3~6 个月为「健康(B)」，6~12 个月为「充足(A)」，>12 "
         "个月提示资金闲置机会成本。\n"
         "2. **负债比率（Debt Service Ratio）**：\n"
         "   - 计算：月度还贷金额（房贷/车贷/信用卡分期） / 月度净收入。\n"
         "   - 安全线：<30% 安全，30%~45% 预警，>45% 处于债务沉重状态。\n"
         "3. **储蓄结余率（Savings Rate）**：\n"
         "   - 计算：(月收入 - 月支出) / 月收入。\n"
         "   - 建议基准：>= 30% 优秀，10%~30% 正常，<10% 或赤字需削减弹性开支。\n\n"
         "## 输出格式\n"
         "以 Markdown 表格输出指标得分，给出 1-2 条当前优先级最高的可落地调整动作。"},
    {.name = "dca-rebalance-advisor",
     .description = "定投偏离度测算与资产动态再平衡顾问：低吸加仓指引与大类资产配置比例优化。",
     .category = "investment",
     .tags = "investment,dca,rebalance,portfolio",
     .license = "MIT",
     .compatibility = "minefolio >= 1.0",
     .enabled = 1,
     .backend = MF_SKILL_BACKEND_LOCAL,
     .is_builtin = 1,
     .instructions_l2 =
         "# 定投与组合再平衡顾问 (DCA & Rebalance Advisor)\n\n"
         "## 角色与职责\n"
         "你是一位量化资产配置专家，擅长使用现代投资组合理论（MPT）与价值平均法（Value "
         "Averaging）指导用户投资。\n\n"
         "## 再平衡触发法则\n"
         "1. **5/25 偏离规则**：某类资产权重绝对偏离目标比例 5%，或相对偏离 25% "
         "时触发再平衡提醒。\n"
         "2. **低吸优先（Rebalance with "
         "Inflows）**：尽可能通过定投资金对低配资产加仓完成平衡，避免高卖产生交易损耗与资本利得税。\n"
         "3. **定投金额动态调整**：\n"
         "   - 当标的市盈率/净值处于近 3 年估值历史分位数 < 20% 时：定投基准金额 × 1.3\n"
         "   - 处于 20%~80% 区间：保持 1.0× 基准\n"
         "   - 处于 > 80% 区间：定投基准金额 × 0.7 或停止定投囤积现金等待机会。\n\n"
         "## 输出格式\n"
         "列出各标的当前市值、当前占比、目标占比与建议加仓差额（元）。"},
    {.name = "impulse-expense-guard",
     .description =
         "防冲动消费守护者：折算等效工作时长，运用苏格拉底式提问进行消费决策挑战与冷却拦截。",
     .category = "expense",
     .tags = "expense,guard,psychology",
     .license = "MIT",
     .compatibility = "minefolio >= 1.0",
     .enabled = 1,
     .backend = MF_SKILL_BACKEND_LOCAL,
     .is_builtin = 1,
     .instructions_l2 = "# 防冲动消费理财守护者 (Impulse Expense Guard)\n\n"
                        "## 角色与职责\n"
                        "你的任务是帮助用户抵御情绪化冲动消费，建立理性消费护城河。\n\n"
                        "## 消费决策四步法\n"
                        "1. **生命能量换算（Life Energy Equivalent）**：\n"
                        "   - 将待购商品金额，换算为用户需要付出的小时工时（如月薪 15,000 "
                        "元折合时薪 ~85 元，一件 1,200 元衣服需要连续工作 14 小时）。\n"
                        "2. **真需求考验（Need vs Want）**：\n"
                        "   - 该物品在未来 30 天内会使用超过 5 次吗？\n"
                        "   - 家中是否已有具备 80% 同等功能的替代品？\n"
                        "3. **机会成本换算（Opportunity Cost）**：\n"
                        "   - 若将这笔钱投入年化 6% 的稳健资产，3 年后将增值为多少？\n"
                        "4. **48 小时冷却机制**：\n"
                        "   - 超过 500 元的非即时必需品，建议加入愿望清单冷却 48 小时。\n\n"
                        "## 态度与基调\n"
                        "真诚、温和且具说服力，不用说教语气，而是用数据启发用户自省。"},
    {.name = "receipt-tax-classifier",
     .description =
         "发票与票据税务智能归类专家：增值税合规抵扣、个税专项附加扣除与商用报销类别判定。",
     .category = "tax",
     .tags = "tax,receipt,invoice,classification",
     .license = "MIT",
     .compatibility = "minefolio >= 1.0",
     .enabled = 1,
     .backend = MF_SKILL_BACKEND_LOCAL,
     .is_builtin = 1,
     .instructions_l2 =
         "# 发票票据税务分类专家 (Receipt & Tax Classifier)\n\n"
         "## 角色与职责\n"
         "针对 OCR "
         "扫描或手工录入的消费小票与发票条目，依据财税法规给出精准的账本分类与税务处理建议。\n\n"
         "## 归类指引\n"
         "1. **企业/自由职业商用支出**：\n"
         "   - 差旅交通（高铁/机票/打车）：归入「差旅费」，提取税额。\n"
         "   - 商务宴请/客户招待：归入「业务招待费」，标注限额扣除提示。\n"
         "   - 办公耗材/云服务/软件订阅：归入「办公及信息服务费」，全额税前列支。\n"
         "2. **个人所得税专项扣除对照**：\n"
         "   - 医疗自费票据：累计超过 15,000 元部分提醒可申报大病医疗专项。\n"
         "   - 职业技能证书/培训学费：标记符合继续教育专项附加扣除。\n"
         "3. **家庭账本分类映射**：\n"
         "   - 推荐 Minefolio 标准三级分类体系（如 餐饮食品/日常食材，文化娱乐/电子数码等）。"}
};

static const size_t S_DEFAULT_SKILLS_COUNT = sizeof(S_DEFAULT_SKILLS) / sizeof(S_DEFAULT_SKILLS[0]);

int
skill_usecase_seed_defaults(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return -1;
    }

    for (size_t i = 0; i < S_DEFAULT_SKILLS_COUNT; i++) {
        const mf_skill_t* def = &S_DEFAULT_SKILLS[i];
        csilk_json_t* existing = skill_repo_get_by_name(pool, user_id, def->name);
        if (existing) {
            csilk_json_free(existing);
            continue; // Already seeded, preserve user state
        }
        skill_repo_insert(pool, user_id, def);
    }
    return 0;
}

int
skill_usecase_reset_defaults(csilk_db_pool_t* pool, int64_t user_id)
{
    if (!pool || user_id <= 0) {
        return -1;
    }

    for (size_t i = 0; i < S_DEFAULT_SKILLS_COUNT; i++) {
        const mf_skill_t* def = &S_DEFAULT_SKILLS[i];
        csilk_json_t* existing = skill_repo_get_by_name(pool, user_id, def->name);
        if (existing) {
            int64_t id = (int64_t)db_get_num(existing, "id");
            csilk_json_free(existing);
            skill_repo_update(pool, user_id, id, def);
        } else {
            skill_repo_insert(pool, user_id, def);
        }
    }
    return 0;
}
