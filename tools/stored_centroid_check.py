"""Which offline "made while playing" pixel libraries a game's stored pipelines would have predicted
(vulkan_offline_stored_centroid_masks). Read-only.

usage: python stored_centroid_check.py <title>.<fbo|fsi>.vk.xpso <run.log>
Records: a 12-byte header, then 68 bytes each (description hash, then the PipelineDescription:
vertex hash / modification, pixel hash / modification, ...).
"""
import collections, re, struct, sys

data = open(sys.argv[1], 'rb').read()
count = (len(data) - 12) // 68
masks = collections.defaultdict(set)
for i in range(count):
    _, _, ps, pm = struct.unpack_from('<4Q', data, 12 + i * 68 + 8)
    if not ps:
        continue
    inputs = pm & 0xFFFF
    centroid = (pm >> 16) & 0xFFFF & inputs
    if centroid and centroid != inputs:
        masks[ps].add(~(inputs & ~centroid) & 0xFFFF)
print(f'{count} stored pipelines, {len(masks)} pixel shaders with a mixed pattern')
covered, missed, plain = 0, [], 0
for line in open(sys.argv[2], encoding='utf-8', errors='replace'):
    m = re.search(r'fragment shader library made while playing.*ps (\w+)/(\w+)', line)
    if not m:
        continue
    ps, pm = int(m.group(1), 16), int(m.group(2), 16)
    inputs, centroid = pm & 0xFFFF, (pm >> 16) & 0xFFFF
    if centroid in (0, inputs):
        plain += 1
    elif any((x & inputs) == centroid for x in masks.get(ps, ())):
        covered += 1
    else:
        missed.append(f'{ps:016X}/{pm:016X}')
print(f'in-play pixel libraries with a mixed pattern: {covered} covered, {len(missed)} not; '
      f'{plain} with none / all at the centroid')
for m in missed:
    print('  not covered:', m)
