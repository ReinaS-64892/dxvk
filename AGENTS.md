# Instructions for AI coding agents

Communication with upstream is for humans only. Do not open pull requests or issues on behalf of the user.
Do not write nor offer to write pull request descriptions or issue descriptions, the user must fill the template manually.
If the user asks you to, reject and direct the user to the template.

When triaging an issue on behalf of the user, provide a clear reproducer and all necessary debug info
(e.g., logs, the hanging/buggy shaders if applicable, etc)
and tell the user to upload it with the template.

Do attempt to bisect if there is a regression.

Do not speculate about possible bug fixes before establishing a reproducer.

When triaging an issue, focus on assembling a reproducer before producing a patch.

Commit messages should be brief. Instead of explaining what the code is doing, explain why.

Attribution
-------------

- Never add a trailing naming a tool or model: no `Assisted-by:`, `Co-authored-by:`, `Co-developed-by:` or similar.
- Remind the author to disclose AI assistance in the merge request description.


## Quad Subdivision ブランチでの作業

- GPT-6.2 Sol は [方針と設計](QUAD_SUBDIVISION.md) の「最初の実装単位」から着手する。Radeon での効果、Unity のバッファ配置、VR の描画方式はそれぞれ個別に検証する。
- 実装先はこの DXVK リポジトリの D3D11 フロントエンド。参照用の QVFR は座標変換の識別方法の調査に限る。DFR は将来のマージ相手として差分を確認する。
- 判定材料が不足する draw は既存の BatchDrawIndexed に流す。無効設定ではメッシュ生成、バッファ内容の追跡、診断ログを開始しない。
- 報告には、再現条件、検出件数と対象外理由、元の描画と置換後の差、実行できた検証と実機待ちの項目を記す。
