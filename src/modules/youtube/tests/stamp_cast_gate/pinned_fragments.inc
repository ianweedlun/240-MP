// YT-SPONSOR-STAMP-CAST-UB-01 pinned oracle fragments.
//
// The three bodies below are BYTE-VERBATIM from the pre-fix dev tip
// (b017c879c5713f50d5cc832815b64adea8240b98). Anchor-extracted sha256:
//   load-cast      f884b8696b3111e2ec4cb55a9a906a822d99e1116d8d59b57b7e3c81b0822b01
//   restamp        6eff89b13082617480078b200cc8e3fc46d946c2121ec2643db4adaead2745d4
//   save-roundtrip 76cdce0b24227e6843ac8ab36eb4193be842994a816ecf29c9dabc105b4796bf
// This file is an oracle, never a product target. Do not update the blocks
// when the product fix lands; check_gate.py fails loudly on any edit.

void GateState::loadBlock()
{
m_sponsorFetchedAt.insert(vid, static_cast<qint64>(
                    o.value(QStringLiteral("fetchedAt")).toDouble(0)));
}

void GateState::restampBlock()
{
const qint64 now = g_now;
for (auto it = m_sponsorFetchedAt.begin(); it != m_sponsorFetchedAt.end(); ++it) {
                if (it.value() <= 0)
                    it.value() = now;
            }
}

void GateState::saveBlock()
{
e.insert(QStringLiteral("fetchedAt"), double(m_sponsorFetchedAt.value(vid)));
}
