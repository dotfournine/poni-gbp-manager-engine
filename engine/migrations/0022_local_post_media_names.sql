-- Google's names of the photos and videos a post shows, in order (D-114 point 4): Google's identity of
-- each item, which an edit's comparison reads. An item without a name is its address, else ''.
ALTER TABLE local_posts ADD COLUMN google_media_names text[] NOT NULL DEFAULT '{}';
-- The names Google showed when the post's edit was last saved, so that an edit that replaces the media
-- stops when Google's changed meanwhile. NULL: an edit saved before this migration, which is not compared.
ALTER TABLE local_post_edits ADD COLUMN base_google_media_names text[];
-- Rows read before this migration: their names are in the stored payload.
UPDATE local_posts
   SET google_media_names = ARRAY(
           SELECT coalesce(m.item->>'name', m.item->>'googleUrl', '')
             FROM jsonb_array_elements(CASE WHEN jsonb_typeof(raw->'media') = 'array' THEN raw->'media' ELSE '[]'::jsonb END)
                  WITH ORDINALITY AS m(item, ord)
            ORDER BY m.ord)
 WHERE raw IS NOT NULL;
