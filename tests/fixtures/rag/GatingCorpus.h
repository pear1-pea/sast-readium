#pragma once

#include <QString>
#include <QStringList>
#include <QVector>

namespace RagTest {

struct GoldSpan {
    QString text;
    int pageIndex = 0;
};

struct CorpusQuery {
    QString text;
    QVector<GoldSpan> goldSpans;
};

struct CorpusDocument {
    QString id;
    QString language;
    QStringList pages;
    QVector<CorpusQuery> answerable;
    QStringList unanswerable;
    bool calibration = false;
};

inline GoldSpan gold(const QString& text, int pageIndex) {
    return {text, pageIndex};
}

inline CorpusQuery query(const QString& text,
                         const QVector<GoldSpan>& goldSpans) {
    return {text, goldSpans};
}

// Every answerable query carries page-labelled gold spans. Relevance is
// measured against those spans, not against the answerable flag. Four
// documents place one gold span on each of two pages (cross-page) and four
// documents repeat a sentence on two pages (duplicate text) so retrieval has
// to prove which page it actually hit. Six extra validation documents per
// language have four unanswerable queries each, bringing every validation
// bucket to 30 positives and 32 negatives.
inline QVector<CorpusDocument> gatingCorpus() {
    return {
        {"library",
         "en",
         {QStringLiteral("Library loans last fourteen days. Reference books "
                         "cannot leave the building."),
          QStringLiteral("Renew a loan online before its due date. Loan "
                         "renewals require a library card.")},
         {query("How long do library loans last?",
                {gold(QStringLiteral("Library loans last fourteen days."), 0)}),
          query(
              "How do I renew a loan?",
              {gold(QStringLiteral("Renew a loan online before its due date."),
                    1)}),
          query(
              "How long do library loans last and how do I renew one?",
              {gold(QStringLiteral("Library loans last fourteen days."), 0),
               gold(QStringLiteral("Renew a loan online before its due date."),
                    1)})},
         {"What is the mortgage interest rate?", "Who invented solar panels?"},
         true},
        {"seed-vault",
         "en",
         {QStringLiteral("The seed vault stores barley at minus eighteen "
                         "degrees Celsius. Inspect moisture before sealing "
                         "packets. Wet packets must be dried.")},
         {query(
              "At what temperature is barley stored?",
              {gold(QStringLiteral("barley at minus eighteen degrees Celsius"),
                    0)}),
          query(
              "When should moisture be inspected?",
              {gold(QStringLiteral("Inspect moisture before sealing packets."),
                    0)}),
          query("What happens to wet packets?",
                {gold(QStringLiteral("Wet packets must be dried."), 0)})},
         {"When does the subway close?", "How is a satellite launched?"},
         true},
        {"museum",
         "en",
         {QStringLiteral("Museum admission is free on Tuesdays. Visitors "
                         "reserve tickets through the website."),
          QStringLiteral("Museum admission is free on Tuesdays. Flash "
                         "photography is prohibited in the painting gallery.")},
         {query("When is museum admission free?",
                {gold(QStringLiteral("Museum admission is free on Tuesdays."),
                      0)}),
          query("How do visitors reserve tickets?",
                {gold(QStringLiteral("Visitors reserve tickets through the "
                                     "website."),
                      0)}),
          query("Is flash photography allowed?",
                {gold(QStringLiteral("Flash photography is prohibited in the "
                                     "painting gallery."),
                      1)})},
         {"How much does dental insurance cost?",
          "What is the boiling point of mercury?"},
         true},
        {"backup",
         "en",
         {QStringLiteral("Encrypted backups run nightly at two o'clock. "
                         "Snapshots expire after thirty days."),
          QStringLiteral("Restore by selecting a snapshot and verifying its "
                         "checksum. Restore failures must be reported.")},
         {query("When do backups run?",
                {gold(QStringLiteral("Encrypted backups run nightly at two "
                                     "o'clock."),
                      0)}),
          query("How do I restore a snapshot?",
                {gold(QStringLiteral("Restore by selecting a snapshot and "
                                     "verifying its checksum."),
                      1)}),
          query("When do backups run and how do I restore a snapshot?",
                {gold(QStringLiteral("Encrypted backups run nightly at two "
                                     "o'clock."),
                      0),
                 gold(QStringLiteral("Restore by selecting a snapshot and "
                                     "verifying its checksum."),
                      1)})},
         {"Where do penguins nest?", "How is a surgical wound treated?"},
         true},
        {"orchard",
         "en",
         {QStringLiteral("Young apple trees require weekly irrigation. Stop "
                         "irrigation when the soil is saturated. Prune damaged "
                         "branches during dormancy.")},
         {query("How often do young apple trees need irrigation?",
                {gold(QStringLiteral("Young apple trees require weekly "
                                     "irrigation."),
                      0)}),
          query("When should irrigation stop?",
                {gold(QStringLiteral("Stop irrigation when the soil is "
                                     "saturated."),
                      0)}),
          query("When should damaged branches be pruned?",
                {gold(QStringLiteral("Prune damaged branches during dormancy."),
                      0)})},
         {"Which compiler supports this executable?",
          "How are train fares calculated?"},
         true},
        {"laboratory",
         "en",
         {QStringLiteral("Laboratory visitors wear goggles. Wash glassware "
                         "with distilled water and air dry it. Broken glass "
                         "belongs in the rigid disposal container.")},
         {query("What must laboratory visitors wear?",
                {gold(QStringLiteral("Laboratory visitors wear goggles."), 0)}),
          query("How should glassware be washed?",
                {gold(QStringLiteral("Wash glassware with distilled water and "
                                     "air dry it."),
                      0)}),
          query("Where does broken glass belong?",
                {gold(QStringLiteral("Broken glass belongs in the rigid "
                                     "disposal container."),
                      0)})},
         {"Who wrote the opera?", "When are property taxes due?"},
         true},
        {"ferry",
         "en",
         {QStringLiteral("The island ferry departs at seven in the morning. "
                         "Sailings are cancelled during lightning storms."),
          QStringLiteral("The island ferry departs at seven in the morning. "
                         "Passengers board through the east gate.")},
         {query("When does the island ferry depart?",
                {gold(QStringLiteral("The island ferry departs at seven in the "
                                     "morning."),
                      1)}),
          query("Where do passengers board?",
                {gold(QStringLiteral("Passengers board through the east gate."),
                      1)}),
          query("When are sailings cancelled?",
                {gold(QStringLiteral("Sailings are cancelled during lightning "
                                     "storms."),
                      0)})},
         {"What is the reactor pressure?",
          "How does a compiler allocate registers?"},
         false},
        {"pottery",
         "en",
         {QStringLiteral("Stoneware is fired at twelve hundred degrees "
                         "Celsius. Let the kiln cool before opening. Cracked "
                         "bowls must not be used for food.")},
         {query("At what temperature is stoneware fired?",
                {gold(QStringLiteral("Stoneware is fired at twelve hundred "
                                     "degrees Celsius."),
                      0)}),
          query("When may the kiln be opened?",
                {gold(QStringLiteral("Let the kiln cool before opening."), 0)}),
          query("Can cracked bowls be used for food?",
                {gold(QStringLiteral("Cracked bowls must not be used for "
                                     "food."),
                      0)})},
         {"What is the city population?", "How many seats are in parliament?"},
         false},
        {"clinic",
         "en",
         {QStringLiteral("The vaccination clinic accepts appointments on "
                         "Fridays. Bring an identity card and previous "
                         "vaccination records. Fever requires postponement.")},
         {query("When does the clinic accept appointments?",
                {gold(QStringLiteral("The vaccination clinic accepts "
                                     "appointments on Fridays."),
                      0)}),
          query("What records should I bring?",
                {gold(QStringLiteral("Bring an identity card and previous "
                                     "vaccination records."),
                      0)}),
          query("What happens if I have a fever?",
                {gold(QStringLiteral("Fever requires postponement."), 0)})},
         {"Which mineral forms granite?", "How does ocean salinity vary?"},
         false},
        {"observatory",
         "en",
         {QStringLiteral("The observatory opens after sunset. Cover white "
                         "lights with red filters. The telescope dome remains "
                         "closed in strong wind.")},
         {query(
              "When does the observatory open?",
              {gold(QStringLiteral("The observatory opens after sunset."), 0)}),
          query("How should white lights be covered?",
                {gold(QStringLiteral("Cover white lights with red filters."),
                      0)}),
          query("When does the telescope dome remain closed?",
                {gold(QStringLiteral("The telescope dome remains closed in "
                                     "strong wind."),
                      0)})},
         {"How are corporate dividends taxed?", "Which fabric resists bleach?"},
         false},
        {"档案室",
         "zh",
         {QStringLiteral("档案借阅期限为七天。涉密档案不得带离阅览室。"),
          QStringLiteral("归还前须核对卷宗编号并登记。逾期未还暂停借阅。")},
         {query(QStringLiteral("档案借阅期限是多少"),
                {gold(QStringLiteral("档案借阅期限为七天"), 0)}),
          query(QStringLiteral("归还档案需要做什么"),
                {gold(QStringLiteral("归还前须核对卷宗编号并登记"), 1)}),
          query(QStringLiteral("档案借阅和归还有哪些要求"),
                {gold(QStringLiteral("档案借阅期限为七天"), 0),
                 gold(QStringLiteral("归还前须核对卷宗编号并登记"), 1)})},
         {QStringLiteral("火星距离地球多远"),
          QStringLiteral("汽车轮胎如何更换")},
         true},
        {"茶园",
         "zh",
         {QStringLiteral("茶叶在清晨露水干燥后采摘。鲜叶应摊放在竹席上通风。"),
          QStringLiteral("茶叶在清晨露水干燥后采摘。雨天暂停采摘。")},
         {query(QStringLiteral("茶叶什么时候采摘"),
                {gold(QStringLiteral("茶叶在清晨露水干燥后采摘"), 1)}),
          query(QStringLiteral("鲜叶如何摊放"),
                {gold(QStringLiteral("鲜叶应摊放在竹席上通风"), 0)}),
          query(QStringLiteral("雨天是否采摘茶叶"),
                {gold(QStringLiteral("雨天暂停采摘"), 1)})},
         {QStringLiteral("电梯额定载重是多少"), QStringLiteral("肺炎如何诊断")},
         true},
        {"游泳馆",
         "zh",
         {QStringLiteral("游泳馆周一闭馆维护。入池前需要淋浴并佩戴泳帽。雷暴"
                         "期间室外泳池关闭。")},
         {query(QStringLiteral("游泳馆周几闭馆"),
                {gold(QStringLiteral("游泳馆周一闭馆维护"), 0)}),
          query(QStringLiteral("入池前需要准备什么"),
                {gold(QStringLiteral("入池前需要淋浴并佩戴泳帽"), 0)}),
          query(QStringLiteral("雷暴期间泳池是否开放"),
                {gold(QStringLiteral("雷暴期间室外泳池关闭"), 0)})},
         {QStringLiteral("债券收益率如何计算"),
          QStringLiteral("水稻品种有哪些")},
         true},
        {"机房",
         "zh",
         {QStringLiteral("机房温度维持在二十二摄氏度。更换硬盘前必须关闭设备"
                         "电源。未经授权禁止连接移动存储器。")},
         {query(QStringLiteral("机房温度是多少"),
                {gold(QStringLiteral("机房温度维持在二十二摄氏度"), 0)}),
          query(QStringLiteral("更换硬盘前应该做什么"),
                {gold(QStringLiteral("更换硬盘前必须关闭设备电源"), 0)}),
          query(QStringLiteral("能否连接移动存储器"),
                {gold(QStringLiteral("未经授权禁止连接移动存储器"), 0)})},
         {QStringLiteral("国际航班行李限额是多少"),
          QStringLiteral("珊瑚如何繁殖")},
         true},
        {"烘焙",
         "zh",
         {QStringLiteral("面包面团发酵四十分钟。烤箱预热至一百八十摄氏度。"
                         "未冷却的面包不能密封包装。")},
         {query(QStringLiteral("面团发酵多久"),
                {gold(QStringLiteral("面包面团发酵四十分钟"), 0)}),
          query(QStringLiteral("烤箱预热温度是多少"),
                {gold(QStringLiteral("烤箱预热至一百八十摄氏度"), 0)}),
          query(QStringLiteral("面包何时可以密封包装"),
                {gold(QStringLiteral("未冷却的面包不能密封包装"), 0)})},
         {QStringLiteral("专利申请需要哪些材料"),
          QStringLiteral("卫星轨道高度是多少")},
         true},
        {"登山",
         "zh",
         {QStringLiteral("登山队早晨六点集合。行进时保持两人结伴。遇到落石"
                         "立即远离崖壁并通知领队。")},
         {query(QStringLiteral("登山队几点集合"),
                {gold(QStringLiteral("登山队早晨六点集合"), 0)}),
          query(QStringLiteral("行进时如何结伴"),
                {gold(QStringLiteral("行进时保持两人结伴"), 0)}),
          query(QStringLiteral("遇到落石怎么办"),
                {gold(QStringLiteral("遇到落石立即远离崖壁并通知领队"), 0)})},
         {QStringLiteral("银行贷款利率是多少"),
          QStringLiteral("软件许可证如何购买")},
         true},
        {"温室",
         "zh",
         {QStringLiteral("温室番茄每天检查叶片。夜间最低温度不得低于十五"
                         "摄氏度。"),
          QStringLiteral("发现蚜虫时隔离受害植株。隔离植株需要单独记录。")},
         {query(QStringLiteral("番茄叶片多久检查一次"),
                {gold(QStringLiteral("温室番茄每天检查叶片"), 0)}),
          query(QStringLiteral("发现蚜虫怎么处理"),
                {gold(QStringLiteral("发现蚜虫时隔离受害植株"), 1)}),
          query(QStringLiteral("番茄叶片多久检查一次，发现蚜虫怎么处理"),
                {gold(QStringLiteral("温室番茄每天检查叶片"), 0),
                 gold(QStringLiteral("发现蚜虫时隔离受害植株"), 1)})},
         {QStringLiteral("音乐会在哪里举办"),
          QStringLiteral("高速列车票价是多少")},
         false},
        {"自行车",
         "zh",
         {QStringLiteral("自行车出发前检查刹车。链条每月润滑一次。"),
          QStringLiteral("自行车出发前检查刹车。雨天骑行应降低速度并开启"
                         "车灯。")},
         {query(QStringLiteral("出发前检查什么"),
                {gold(QStringLiteral("自行车出发前检查刹车"), 1)}),
          query(QStringLiteral("链条多久润滑一次"),
                {gold(QStringLiteral("链条每月润滑一次"), 0)}),
          query(QStringLiteral("雨天骑行有哪些要求"),
                {gold(QStringLiteral("雨天骑行应降低速度并开启车灯"), 1)})},
         {QStringLiteral("海底火山如何形成"),
          QStringLiteral("护照办理周期多久")},
         false},
        {"陶瓷展",
         "zh",
         {QStringLiteral("陶瓷展览每天九点开放。团体参观需要提前预约。展品"
                         "禁止触摸和使用闪光灯拍摄。")},
         {query(QStringLiteral("陶瓷展览几点开放"),
                {gold(QStringLiteral("陶瓷展览每天九点开放"), 0)}),
          query(QStringLiteral("团体参观是否需要预约"),
                {gold(QStringLiteral("团体参观需要提前预约"), 0)}),
          query(QStringLiteral("参观展品有哪些禁止事项"),
                {gold(QStringLiteral("展品禁止触摸和使用闪光灯拍摄"), 0)})},
         {QStringLiteral("电池能量密度是多少"),
          QStringLiteral("航天器如何返回地面")},
         false},
        {"录音室",
         "zh",
         {QStringLiteral("录音室预约时段为两小时。录音前关闭手机提示音。"
                         "饮料不得放在调音台旁。")},
         {query(QStringLiteral("录音室预约时段多长"),
                {gold(QStringLiteral("录音室预约时段为两小时"), 0)}),
          query(QStringLiteral("录音前手机如何设置"),
                {gold(QStringLiteral("录音前关闭手机提示音"), 0)}),
          query(QStringLiteral("饮料可以放在哪里"),
                {gold(QStringLiteral("饮料不得放在调音台旁"), 0)})},
         {QStringLiteral("矿石如何冶炼"), QStringLiteral("海豚寿命有多长")},
         false},
        {"harbor",
         "en",
         {QStringLiteral(
             "The harbor office issues mooring permits on weekdays. "
             "Boats must show a registration number. Fuel sales "
             "stop during storms.")},
         {query("When does the harbor office issue mooring permits?",
                {gold(QStringLiteral("The harbor office issues mooring permits "
                                     "on weekdays."),
                      0)}),
          query("What must boats show?",
                {gold(QStringLiteral("Boats must show a registration number."),
                      0)}),
          query("When do fuel sales stop?",
                {gold(QStringLiteral("Fuel sales stop during storms."), 0)})},
         {"What causes volcanic eruptions?", "How do migratory birds navigate?",
          "What is the legal voting age?", "How is olive oil extracted?"},
         false},
        {"planetarium",
         "en",
         {QStringLiteral("The planetarium dome opens at six in the evening. "
                         "Tickets sell out on weekends. Photography without "
                         "flash is allowed in the lobby.")},
         {query("When does the planetarium dome open?",
                {gold(QStringLiteral("The planetarium dome opens at six in the "
                                     "evening."),
                      0)}),
          query("When do tickets sell out?",
                {gold(QStringLiteral("Tickets sell out on weekends."), 0)}),
          query("Where is photography without flash allowed?",
                {gold(QStringLiteral("Photography without flash is allowed in "
                                     "the lobby."),
                      0)})},
         {"What is the population of Iceland?",
          "How does a catalytic converter work?",
          "Which planet has the most moons?", "How is linen fabric woven?"},
         false},
        {"pharmacy",
         "en",
         {QStringLiteral("The pharmacy verifies prescriptions before "
                         "dispensing. Refrigerated medicine is stored at four "
                         "degrees Celsius. Return unused medicine to the "
                         "collection box.")},
         {query("What does the pharmacy verify before dispensing?",
                {gold(QStringLiteral("The pharmacy verifies prescriptions "
                                     "before dispensing."),
                      0)}),
          query("At what temperature is refrigerated medicine stored?",
                {gold(QStringLiteral("Refrigerated medicine is stored at four "
                                     "degrees Celsius."),
                      0)}),
          query("Where should unused medicine be returned?",
                {gold(QStringLiteral("Return unused medicine to the collection "
                                     "box."),
                      0)})},
         {"How do glaciers form?", "What is the speed of sound in water?",
          "Which currency is used in Brazil?", "How are violin strings tuned?"},
         false},
        {"vineyard",
         "en",
         {QStringLiteral(
             "Grape harvest begins after the sugar reading reaches "
             "twenty degrees Brix. Pickers sterilize buckets "
             "between rows. Wet grapes are dried before pressing.")},
         {query("When does grape harvest begin?",
                {gold(QStringLiteral("Grape harvest begins after the sugar "
                                     "reading reaches twenty degrees Brix."),
                      0)}),
          query("What do pickers sterilize between rows?",
                {gold(QStringLiteral("Pickers sterilize buckets between rows."),
                      0)}),
          query("What happens to wet grapes before pressing?",
                {gold(QStringLiteral("Wet grapes are dried before pressing."),
                      0)})},
         {"How is aluminum recycled?", "What causes thunder?",
          "How many bones are in the human hand?",
          "Which language is spoken in Peru?"},
         false},
        {"workshop",
         "en",
         {QStringLiteral("The woodworking workshop requires hearing protection "
                         "near the saw. Sanding dust is collected by the "
                         "extractor. Solvents stay in the locked cabinet.")},
         {query(
              "What is required near the saw?",
              {gold(QStringLiteral("The woodworking workshop requires hearing "
                                   "protection near the saw."),
                    0)}),
          query("How is sanding dust collected?",
                {gold(QStringLiteral("Sanding dust is collected by the "
                                     "extractor."),
                      0)}),
          query("Where do solvents stay?",
                {gold(QStringLiteral("Solvents stay in the locked cabinet."),
                      0)})},
         {"How is a bridge cable tested?", "What is the melting point of lead?",
          "How do salmon return to spawn?",
          "Which vitamin is found in citrus fruit?"},
         false},
        {"theater",
         "en",
         {QStringLiteral("The theater box office opens at noon. Latecomers "
                         "wait in the lobby until the interval. Recording "
                         "during performances is prohibited.")},
         {query("When does the theater box office open?",
                {gold(QStringLiteral("The theater box office opens at noon."),
                      0)}),
          query("Where do latecomers wait until the interval?",
                {gold(QStringLiteral("Latecomers wait in the lobby until the "
                                     "interval."),
                      0)}),
          query("What is prohibited during performances?",
                {gold(QStringLiteral("Recording during performances is "
                                     "prohibited."),
                      0)})},
         {"How are diamonds cut?", "What is the boiling point of nitrogen?",
          "How do bees communicate?", "Which country invented paper?"},
         false},
        {"港口",
         "zh",
         {QStringLiteral("港口办公室工作日办理停泊许可。船只必须展示登记编号。"
                         "雷暴期间停止加油。")},
         {query(QStringLiteral("港口办公室什么时候办理停泊许可"),
                {gold(QStringLiteral("港口办公室工作日办理停泊许可"), 0)}),
          query(QStringLiteral("船只必须展示什么"),
                {gold(QStringLiteral("船只必须展示登记编号"), 0)}),
          query(QStringLiteral("雷暴期间停止什么"),
                {gold(QStringLiteral("雷暴期间停止加油"), 0)})},
         {QStringLiteral("火山喷发如何形成"),
          QStringLiteral("候鸟如何辨别方向"),
          QStringLiteral("法定投票年龄是多少"),
          QStringLiteral("橄榄油如何提取")},
         false},
        {"天文馆",
         "zh",
         {QStringLiteral("天文馆傍晚六点开放。周末门票售罄。大堂允许不使用"
                         "闪光灯拍照。")},
         {query(QStringLiteral("天文馆几点开放"),
                {gold(QStringLiteral("天文馆傍晚六点开放"), 0)}),
          query(QStringLiteral("周末门票情况如何"),
                {gold(QStringLiteral("周末门票售罄"), 0)}),
          query(QStringLiteral("大堂允许怎样拍照"),
                {gold(QStringLiteral("大堂允许不使用闪光灯拍照"), 0)})},
         {QStringLiteral("冰岛人口是多少"),
          QStringLiteral("三元催化器如何工作"),
          QStringLiteral("哪颗行星卫星最多"), QStringLiteral("亚麻布如何织造")},
         false},
        {"药房",
         "zh",
         {QStringLiteral("药房发放处方药前核对处方。冷藏药品保存在四摄氏度。"
                         "未用完的药品投入回收箱。")},
         {query(QStringLiteral("药房发药前核对什么"),
                {gold(QStringLiteral("药房发放处方药前核对处方"), 0)}),
          query(QStringLiteral("冷藏药品保存在多少度"),
                {gold(QStringLiteral("冷藏药品保存在四摄氏度"), 0)}),
          query(QStringLiteral("未用完的药品如何处置"),
                {gold(QStringLiteral("未用完的药品投入回收箱"), 0)})},
         {QStringLiteral("冰川如何形成"), QStringLiteral("水中声速是多少"),
          QStringLiteral("巴西使用什么货币"),
          QStringLiteral("小提琴琴弦如何调音")},
         false},
        {"葡萄园",
         "zh",
         {QStringLiteral("葡萄糖度达到二十度后开始采收。采摘工在行间消毒"
                         "水桶。湿葡萄压榨前需要晾干。")},
         {query(QStringLiteral("葡萄什么时候开始采收"),
                {gold(QStringLiteral("葡萄糖度达到二十度后开始采收"), 0)}),
          query(QStringLiteral("采摘工在行间消毒什么"),
                {gold(QStringLiteral("采摘工在行间消毒水桶"), 0)}),
          query(QStringLiteral("湿葡萄压榨前需要做什么"),
                {gold(QStringLiteral("湿葡萄压榨前需要晾干"), 0)})},
         {QStringLiteral("铝如何回收"), QStringLiteral("雷声如何产生"),
          QStringLiteral("人手有多少块骨头"),
          QStringLiteral("秘鲁使用什么语言")},
         false},
        {"木工房",
         "zh",
         {QStringLiteral("木工房靠近锯台必须佩戴护耳。打磨粉尘由吸尘器收集。"
                         "溶剂存放在上锁的柜子里。")},
         {query(QStringLiteral("靠近锯台必须佩戴什么"),
                {gold(QStringLiteral("木工房靠近锯台必须佩戴护耳"), 0)}),
          query(QStringLiteral("打磨粉尘由什么收集"),
                {gold(QStringLiteral("打磨粉尘由吸尘器收集"), 0)}),
          query(QStringLiteral("溶剂存放在哪里"),
                {gold(QStringLiteral("溶剂存放在上锁的柜子里"), 0)})},
         {QStringLiteral("桥梁缆索如何检测"), QStringLiteral("铅的熔点是多少"),
          QStringLiteral("鲑鱼如何洄游产卵"),
          QStringLiteral("哪种维生素存在于柑橘类水果")},
         false},
        {"剧院",
         "zh",
         {QStringLiteral("剧院售票处中午开放。迟到观众在休息厅等待幕间入场。"
                         "演出期间禁止录音。")},
         {query(QStringLiteral("剧院售票处几点开放"),
                {gold(QStringLiteral("剧院售票处中午开放"), 0)}),
          query(QStringLiteral("迟到观众在哪里等待"),
                {gold(QStringLiteral("迟到观众在休息厅等待幕间入场"), 0)}),
          query(QStringLiteral("演出期间禁止什么"),
                {gold(QStringLiteral("演出期间禁止录音"), 0)})},
         {QStringLiteral("钻石如何切割"), QStringLiteral("氮的沸点是多少"),
          QStringLiteral("蜜蜂如何交流"), QStringLiteral("哪个国家发明了纸")},
         false}};
}

}  // namespace RagTest
