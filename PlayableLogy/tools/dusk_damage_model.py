"""Power-based damage formulas recovered from both executables.

E&L DX (ACT_DAMAGE_HP handler at 0x1401bdf6d, base at 0x1401c3290):
    B = power * ATK / 100 * (Lv ** 1.65 / 50 + 100) / 100
    damage = max(B - DEF // 4, B // 5) * multiplier
  ATK is stat 5 (ACT_HEAL_HP_BY_ATK reads it), Lv is stat 0 plus trait
  bonus 0xa9, DEF is the target's stat 6. Elemental effects
  (attribute != -1) skip the DEF term.

Sophie DX (handler at 0x140360df4, range adjust at 0x140360670):
    low  = dmgMin * power / 100 + (ATK - DEF) / 5
    high = dmgMax * power / 100 + (ATK - DEF) / 5
    if ATK > DEF: low  += (ATK - DEF) ** 0.8
    if DEF > ATK: high -= (DEF - ATK) ** 0.8
    swap if low > high, clamp both to at least 1, then roll in [low, high]
  ATK is stat 8 (ACT_HEAL_HP_BY_ATK reads it), DEF is the target's
  stat 9, dmgMin/dmgMax are stats 11/12 (monster stat words 5 and 6).
  Some attackers multiply ATK by 1.2 first (unresolved condition).

Both games roll power uniformly between the skill slot's min and max first.
"""


def eal_damage(power, atk, level, defense, elemental=False, multiplier=1.0):
    base = int(int(power * atk / 100) * (level ** 1.65 / 50 + 100) / 100)
    if elemental:
        damage = base
    else:
        damage = max(base - defense // 4, base // 5)
    return int(damage * multiplier)


def sophie_range(power, atk, defense, dmg_min, dmg_max):
    bonus = int((atk - defense) / 5)
    low = dmg_min * power // 100 + bonus
    high = dmg_max * power // 100 + bonus
    if atk > defense:
        low += int((atk - defense) ** 0.8)
    elif defense > atk:
        high -= int((defense - atk) ** 0.8)
    if low > high:
        low, high = high, low
    return max(low, 1), max(high, 1)


def mean(pair):
    return sum(pair) / 2


def eal_mean(power_range, atk, level, defense, elemental=False):
    low, high = power_range
    return mean((eal_damage(low, atk, level, defense, elemental),
                 eal_damage(high, atk, level, defense, elemental)))


def sophie_mean(power_range, atk, defense, dmg_min, dmg_max):
    low, high = power_range
    return mean((mean(sophie_range(low, atk, defense, dmg_min, dmg_max)),
                 mean(sophie_range(high, atk, defense, dmg_min, dmg_max))))


def matching_damage_base(atk, level, defense):
    """dmgMin = dmgMax that makes a 100% Sophie hit equal a 100% E&L hit at DEF."""
    target = eal_damage(100, atk, level, defense)
    lo, hi = sophie_range(100, atk, defense, 0, 0)
    return max(0, round(target - mean((lo, hi))))


# Party DEF at which a calibrated monster's ATK-vs-DEF shift equals E&L's
# DEF/4 subtraction. Sophie party DEF depends on crafted gear, so this is a
# chosen midpoint. Calibrated at 300, power 54 stays within about 8% of
# E&L for DEF 50 to 600 and power 200 within about 2.5%.
REFERENCE_DEF = 300
EAL_ATK_STAT_WORD = 2      # Source stat row: level, HP, ATK, DEF, SPD.
SOPHIE_ATK_WORD = 2        # Sophie stat row: level, HP, ATK, DEF, SPD, dmgMin, dmgMax.
SOPHIE_DMG_WORDS = (5, 6)


def eal_base(atk, level):
    """E&L damage of a 100% power hit before DEF (the power slope times 100)."""
    return round(atk * (level ** 1.65 / 50 + 100) / 100)


def sophie_intercept(atk, defense):
    """Mean ATK-vs-DEF shift of a Sophie hit, without the clamp to 1."""
    shift = (atk - defense) / 5
    if atk > defense:
        return shift + 0.5 * (atk - defense) ** 0.8
    return shift - 0.5 * (defense - atk) ** 0.8


def calibrated_atk(defense):
    """Sophie ATK whose shift at `defense` equals E&L's -DEF/4."""
    low, high = 0.0, 100000.0
    for _ in range(100):
        middle = (low + high) / 2
        if sophie_intercept(middle, defense) < -defense / 4:
            low = middle
        else:
            high = middle
    return round(low)


def calibrate(atk, level, reference_def=REFERENCE_DEF):
    """Sophie dmgMin/dmgMax and ATK that reproduce E&L's power-based damage."""
    base = eal_base(atk, level)
    sophie_atk = calibrated_atk(reference_def)
    errors = {}
    for defense in (100, 300, 600):
        for power in (50, 100, 200):
            expected = eal_damage(power, atk, level, defense)
            actual = mean(sophie_range(power, sophie_atk, defense, base, base))
            errors[f"def{defense}_power{power}"] = round(100 * (actual - expected) / max(expected, 1), 1)
    return {"source_atk": atk, "level": level, "reference_def": reference_def,
            "dmg_min": base, "dmg_max": base, "sophie_atk": sophie_atk,
            "percent_error_vs_eal": errors}
