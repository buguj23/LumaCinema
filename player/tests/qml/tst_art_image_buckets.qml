import QtQuick
import QtTest
import LumaCinema

Item {
    id: root
    width: 640
    height: 480

    Item { id: host; anchors.fill: parent; visible: true }

    Component {
        id: artImageComp
        ArtImage {
            width: 320
            height: 180
            radius: 12
            maxDim: 1200
            source: "/tmp/luma_test_artwork_card.jpg"
        }
    }

    TestCase {
        name: "ArtImageBucketsAndColorGeneration"
        when: windowShown

        function findInnerImage(item) {
            for (let i = 0; i < item.children.length; ++i) {
                let child = item.children[i]
                if (child && child.hasOwnProperty("sourceSize") && child.hasOwnProperty("fillMode")) {
                    return child
                }
            }
            return null
        }

        function test_url_bucket_stability_across_resize_steps() {
            var art = createTemporaryObject(artImageComp, host)
            verify(art !== null)

            var initialUrl = art.resolvedSource
            verify(initialUrl.indexOf("image://rounded/") === 0, "ArtImage uses image://rounded provider for local paths")

            // Simulate dragging the window edge across ArchiveResumeCard widths (every ~8-24px)
            var widths = [280, 296, 312, 328, 360, 400, 448, 512]
            for (let i = 0; i < widths.length; ++i) {
                art.width = widths[i]
                art.height = Math.round(widths[i] * 9 / 16)
                compare(art.resolvedSource, initialUrl,
                        "ArtImage resolvedSource remains 100% stable across resize width " + widths[i])
            }

            // Verify inner Image has explicit sourceSize matching bucketW x bucketH and within 960 ceiling
            var img = findInnerImage(art)
            verify(img !== null, "ArtImage contains inner Image element")
            compare(img.sourceSize, Qt.size(art.bucketW, art.bucketH),
                    "Inner Image sets explicit sourceSize to discrete bucket dimensions")
            verify(art.bucketW <= 960 && art.bucketH <= 960,
                   "ArtImage discrete bucket dimensions stay within 960x960 ceiling")
        }

        function test_color_generation_invalidation_in_query_string() {
            var art = createTemporaryObject(artImageComp, host)
            verify(art !== null)

            var genBefore = Desktop.artworkColorGeneration
            var urlBefore = art.resolvedSource
            verify(urlBefore.indexOf("?v=") > 0, "ArtImage URL includes ?v= cache-busting query")
            verify(urlBefore.endsWith("-" + genBefore),
                   "ArtImage ?v= appends Desktop.artworkColorGeneration (" + genBefore + ")")

            // Switch display color target between sRGB and Display P3
            Desktop.setArtworkColorTarget(true)
            var genP3 = Desktop.artworkColorGeneration
            verify(genP3 > genBefore, "Desktop.artworkColorGeneration increments on color target switch")
            var urlP3 = art.resolvedSource
            verify(urlP3 !== urlBefore, "ArtImage resolvedSource invalidates on Display P3 switch")
            verify(urlP3.endsWith("-" + genP3), "ArtImage ?v= reflects new Display P3 color generation")

            Desktop.setArtworkColorTarget(false)
            var genSrgb = Desktop.artworkColorGeneration
            verify(genSrgb > genP3, "Desktop.artworkColorGeneration increments when switching back to sRGB")
            verify(art.resolvedSource.endsWith("-" + genSrgb), "ArtImage ?v= reflects new sRGB color generation")
        }

        function test_aspect_buckets_and_targeted_file_revision_update() {
            var artA = createTemporaryObject(artImageComp, host, {
                width: 200,
                height: 300,
                source: "/tmp/luma_test_poster_a.jpg"
            })
            var artB = createTemporaryObject(artImageComp, host, {
                width: 100,
                height: 56,
                source: "/tmp/luma_test_thumb_b.jpg"
            })
            verify(artA !== null && artB !== null)

            // Portrait 2:3 bucket
            compare(artA.bucketW, Math.round(208 * artA.dpr))
            compare(artA.bucketH, Math.round(300 * artA.dpr))

            // Tiny landscape bucket
            compare(artB.bucketW, Math.round(160 * artB.dpr))
            compare(artB.bucketH, Math.round(90 * artB.dpr))

            // Targeted fileRevisionChanged signal updates only matching ArtImage
            var urlB_before = artB.resolvedSource
            Desktop.fileRevisionChanged("/tmp/luma_test_poster_a.jpg", "999999-4242")
            verify(artA.resolvedSource.indexOf("?v=999999-4242-") > 0,
                   "Matching ArtImage updates ?v= revision on Desktop.fileRevisionChanged")
            compare(artB.resolvedSource, urlB_before,
                    "Non-matching ArtImage URL stays unchanged when another path updates")
        }
    }
}
