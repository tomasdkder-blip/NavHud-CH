package aer.app.navhud

/**
 * Simulated navigation pushes. These let you drive the ESP32 HUD over BLE
 * without any navigation app or third-party SDK.
 *
 * Payload format (v2):
 *   NH2|<code>|<distance>|<road>|<bottom>|<mode>|<speed>\n
 *     code     - turn code: L/R/S/C/U/KL/KR/A ...
 *     distance - metres to the next manoeuvre, e.g. "500m" or "1.2km"
 *     road     - current road name
 *     bottom   - name of the road after the next turn
 *     mode     - 0 = cruise page, 1 = guidance page
 *     speed    - vehicle speed in km/h
 */
data class SimPush(
    val label: String,
    val code: String,
    val distance: String,
    val road: String,
    val bottom: String,
    val mode: Int = 1,
    val speed: Int = 0
)

object SimulatedPushes {
    val presets = listOf(
        // Cruise page (mode = 0): current road + speed + next-turn info.
        SimPush("巡航 60km/h", "S", "1200m", "南四环中路辅路", "南四环中路", 0, 60),
        SimPush("巡航 0km/h", "S", "800m", "海琼高速", "龙昆南路", 0, 0),
        // Guidance page (mode = 1): turn manoeuvre.
        SimPush("左转", "L", "200m", "建设路", "中山路", 1, 32),
        SimPush("右转", "R", "300m", "三里屯路", "朝阳路", 1, 45),
        SimPush("直行", "S", "500m", "朝阳路", "东三环", 1, 58),
        SimPush("掉头", "U", "120m", "人民路", "人民路", 1, 18),
        SimPush("到达目的地", "A", "0m", "终点", "行程结束", 1, 0),
    )

    fun buildPayload(push: SimPush): String =
        "NH2|${push.code}|${push.distance}|${push.road}|${push.bottom}|${push.mode}|${push.speed}\n"
}
