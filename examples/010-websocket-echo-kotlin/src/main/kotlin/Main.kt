/*
 * Copyright 2026 The A11 Authors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

import a11.ActionRegistry
import a11.ActionSchema
import a11.NodeMap
import a11.Session
import a11.WebSocketServer
import a11.WireStream
import kotlinx.coroutines.flow.toList
import kotlinx.coroutines.runBlocking

fun main(args: Array<String>) = runBlocking {
    val port = args.firstOrNull()?.toIntOrNull() ?: 0
    ActionRegistry().use { registry ->
        ActionSchema.Builder("echo", "Echoes lines back to the caller")
            .input("message", "text")
            .output("reply", "text")
            .build()
            .use { schema ->
                registry.register(schema, this) { action ->
                    action.input("message").use { input ->
                        action.output("reply").use { output ->
                            input.chunks().collect { chunk ->
                                chunk.use { c -> output.putText("Echo: ${c.utf8Text()}") }
                            }
                            output.finalizeStream(wait = true, closeWriter = true)
                        }
                    }
                }

                WebSocketServer.start(port = port, registry = registry).use { server ->
                    WireStream.connectWebSocket("ws://127.0.0.1:${server.port}/a11").use { stream ->
                        NodeMap().use { nodeMap ->
                            Session.create(nodeMap, null).use { session ->
                                session.addStream(stream, accept = false)
                                registry
                                    .makeAction(
                                        "echo",
                                        nodeMap = nodeMap,
                                        stream = stream,
                                        session = session,
                                    )
                                    .use { action ->
                                        action.input("message").use { input ->
                                            input.putText("hello from Kotlin", finalChunk = false)
                                            input.finalizeStream()
                                        }
                                        action.call()
                                        action.waitForDispatch()
                                        action.output("reply").use { output ->
                                            val replies = output.chunks().toList()
                                            try {
                                                replies.forEach { println(it.utf8Text()) }
                                            } finally {
                                                replies.forEach { it.close() }
                                            }
                                        }
                                        action.waitForCompletion()
                                        action.waitForCleanup()
                                    }
                                session.closeSession()
                            }
                        }
                    }
                }
            }
    }
}
