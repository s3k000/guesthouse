# The mesh route's tessellator against Microsoft's

`../check-tessellator.py AIRCONV MESA OUT` runs `air_tessellation.metal` as C++
and compares each patch with Microsoft's published tessellator. It needs no
GPU. **It fails today.** The differences are in the tessellator as it is:

- With fractional factors the points lie elsewhere, by about a tenth of an
  edge in the worst case looked at. Microsoft's code blends the places of the two whole factors, this one
  divides by the fractional factor.
- In quad patches some triangles that share a side don't meet exactly. They
  are apart by at most 6/32768 of the patch. Triangle patches meet exactly.
- "Number of triangles" and "the other way round" come from triangles with
  next to no area.

The covered area is right in every case. A quad with all edges at 1 and one
inside factor at 1 gets other points than Microsoft's.
