# Derived References

Do references to other snapshots cut a PHP heap's coded bytes by 10% after metadata, and does that depend on the reference coming from the held-out image's own request chain?

## Instrument

The engine's `p4 provenance` subcommand (`experiments/derived-engine/src/research/p4prov.c`) over the 95 held-out boundary snapshots of the Drupal, Thunder and varbase captures. A reference replaces a span of an image with an artifact id, offset and length coded as varints; the references are the shipped pack, the module and same-site training images, and the residual is coded with zstd level 19 and long-distance matching at window log 27. Every span is verified byte for byte. Total is the reference stream plus the residual, over the same baseline coded whole. Arms: `G0` 16-byte string matches, `G1` complete allocations, `G2` runs of adjacent allocations at one address delta, `G3` whole artifacts, `G4` rebased compiled structures. The control adds `--other-chain`, which drops from each held-out image every reference from its own capture directory, and `--other-class`, which also drops references whose directory shares its leading route word (`drupal-warm-admin` is `warm`). The reference set is one training image per capture directory, 15 images, as in the original run.

## Rows

`raw.jsonl` has a `pooled` row per reference set and group (the pooled and median ratios of each arm) and a `coverage` row (the share of live bytes matched and the share of the output that is the reference stream), parsed from the three summary files. The `prov-*.json` files hold every image's spans, bytes and arm totals; `summary-*.txt` are the aggregations. The default run reproduces the original run on all 95 images, arm by arm.

## Reproduce

```sh
derived p4 provenance --train LIST --out prov-all.json
derived p4 provenance --train LIST --out prov-chain.json --other-chain
derived p4 provenance --train LIST --out prov-class.json --other-class
node scripts/analyze/derived.ts
node scripts/research/evidence.ts
```

## Scope

Fifteen reference images, not every training image, and references from the same site only. The class definition is a choice, because the capture names carry no other route field. The pooled baseline per image comes from the engine's earlier ablation, not from the files here.

## Findings

With every training reference, the pooled ratios are 0.5466 for 16-byte strings and 0.8377 for whole allocations and allocation runs, 1.0000 for whole artifacts and 0.9994 for rebased structures. With the held-out image's own chain removed they are 0.6622, 0.8909, 1.0000 and 0.9994, and also removing its route class changes no arm by more than 0.006. By site, whole allocations reach 0.8809 on Drupal and 0.8682 on Thunder, which meet the 0.90 rule, and 0.9363 on varbase, which does not; pooled over the 95 images the rule is met by 0.009. Every image had at least one same-site reference. Strings match 80% of live bytes but the reference stream is 46% of the output. Whole artifacts and rebased structures do not meet the rule in any set, and the pack and module references of the original run stand at 0.99 to 1.06.
